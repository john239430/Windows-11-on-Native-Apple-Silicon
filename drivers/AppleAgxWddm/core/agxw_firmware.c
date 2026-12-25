/* SPDX-License-Identifier: MIT */

#include "agxw_firmware.h"

#include <stddef.h>

static void agxw_firmware_zero(void *value, size_t size)
{
    unsigned char *bytes = (unsigned char *)value;
    size_t index;

    for (index = 0; index < size; index++) {
        bytes[index] = 0;
    }
}

void agxw_firmware_state_init(struct agxw_firmware_state *state)
{
    if (state != NULL) {
        agxw_firmware_zero(state, sizeof(*state));
    }
}

static int agxw_firmware_ops_complete(const struct agxw_firmware_ops *ops)
{
    return ops != NULL && ops->context != NULL &&
           ops->build_initdata != NULL && ops->release_initdata != NULL &&
           ops->initialize_heaps != NULL && ops->release_heaps != NULL &&
           ops->boot_rtkit != NULL && ops->quiesce_rtkit != NULL &&
           ops->enable_power_auto != NULL &&
           ops->start_firmware_endpoint != NULL &&
           ops->start_doorbell_endpoint != NULL && ops->send_init != NULL &&
           ops->send_device_control_doorbell != NULL &&
           ops->send_kick_firmware_doorbell != NULL &&
           ops->commit_power != NULL;
}

static int agxw_firmware_release_owned(struct agxw_firmware_state *state,
                                       const struct agxw_firmware_ops *ops)
{
    int32_t status;

    /* INIT is the ownership-transfer boundary, but a completed RTKit boot can
     * itself leave shared system buffers owned by firmware.  Quiesce for
     * either condition before freeing any physical page or UAT leaf. */
    if (state->rtkit_booted != 0u) {
        status = ops->quiesce_rtkit(ops->context);
        if (status != 0) {
            state->release_status = status;
            state->recovery_required = 1;
            return AGXW_FIRMWARE_ERR_RECOVERY_REQUIRED;
        }
        state->rtkit_booted = 0;
        state->init_published = 0;
        state->firmware_endpoint_started = 0;
        state->doorbell_endpoint_started = 0;
        state->device_control_sent = 0;
        state->kick_firmware_sent = 0;
    }
    if (state->heaps_ready != 0u) {
        status = ops->release_heaps(ops->context);
        if (status != 0) {
            state->release_status = status;
            state->recovery_required = 1;
            return AGXW_FIRMWARE_ERR_RELEASE;
        }
        state->heaps_ready = 0;
    }
    if (state->initdata_ready != 0u) {
        status = ops->release_initdata(ops->context);
        if (status != 0) {
            state->release_status = status;
            state->recovery_required = 1;
            return AGXW_FIRMWARE_ERR_RELEASE;
        }
        state->initdata_ready = 0;
    }
    state->root_device_address = 0;
    state->power_auto_enabled = 0;
    state->power_committed = 0;
    state->started = 0;
    state->release_status = 0;
    state->recovery_required = 0;
    return AGXW_FIRMWARE_OK;
}

static int agxw_firmware_fail(struct agxw_firmware_state *state,
                              const struct agxw_firmware_ops *ops,
                              int32_t platform_status)
{
    int release_result;

    state->platform_status = platform_status;
    release_result = agxw_firmware_release_owned(state, ops);
    state->transition_active = 0;
    return release_result == AGXW_FIRMWARE_OK
               ? AGXW_FIRMWARE_ERR_PLATFORM
               : release_result;
}

int agxw_firmware_start(struct agxw_firmware_state *state,
                        const struct agxw_firmware_ops *ops)
{
    int32_t status;

    if (state == NULL || ops == NULL) {
        return AGXW_FIRMWARE_ERR_ARGUMENT;
    }
    if (!agxw_firmware_ops_complete(ops)) {
        return AGXW_FIRMWARE_ERR_BACKEND_UNAVAILABLE;
    }
    if (state->started != 0u || state->transition_active != 0u ||
        state->initdata_ready != 0u || state->heaps_ready != 0u ||
        state->rtkit_booted != 0u || state->recovery_required != 0u) {
        return AGXW_FIRMWARE_ERR_STATE;
    }

    state->transition_active = 1;
    state->platform_status = 0;
    state->release_status = 0;
    status = ops->build_initdata(ops->context,
                                 &state->root_device_address);
    if (status != 0 || state->root_device_address == 0u) {
        /* build_initdata may have acquired a strict prefix before the
         * platform failure. Its release callback is required to be
         * idempotent, so treat that prefix as owned and unwind it here. */
        state->initdata_ready = 1;
        return agxw_firmware_fail(
            state, ops, status != 0 ? status : INT32_C(-1));
    }
    state->initdata_ready = 1;

    status = ops->initialize_heaps(ops->context);
    if (status != 0) {
        return agxw_firmware_fail(state, ops, status);
    }
    state->heaps_ready = 1;

    /* Boot may allocate and publish RTKit system buffers before a later
     * handshake step fails. Record the quiescence obligation before entering
     * the platform callback so every partial boot is treated as DMA-owning. */
    state->rtkit_booted = 1;
    status = ops->boot_rtkit(ops->context);
    if (status != 0) {
        return agxw_firmware_fail(state, ops, status);
    }

    status = ops->enable_power_auto(ops->context);
    if (status != 0) {
        return agxw_firmware_fail(state, ops, status);
    }
    state->power_auto_enabled = 1;

    status = ops->start_firmware_endpoint(ops->context);
    if (status != 0) {
        return agxw_firmware_fail(state, ops, status);
    }
    state->firmware_endpoint_started = 1;
    status = ops->start_doorbell_endpoint(ops->context);
    if (status != 0) {
        return agxw_firmware_fail(state, ops, status);
    }
    state->doorbell_endpoint_started = 1;

    status = ops->send_init(ops->context, state->root_device_address);
    if (status != 0) {
        return agxw_firmware_fail(state, ops, status);
    }
    state->init_published = 1;
    status = ops->send_device_control_doorbell(ops->context);
    if (status != 0) {
        return agxw_firmware_fail(state, ops, status);
    }
    state->device_control_sent = 1;
    status = ops->send_kick_firmware_doorbell(ops->context);
    if (status != 0) {
        return agxw_firmware_fail(state, ops, status);
    }
    state->kick_firmware_sent = 1;

    /* PMGR ownership becomes committed only after every firmware-visible
     * message above was accepted.  Any earlier failure therefore takes the
     * PMGR core's abort path when the outer hardware transaction unwinds. */
    status = ops->commit_power(ops->context);
    if (status != 0) {
        return agxw_firmware_fail(state, ops, status);
    }
    state->power_committed = 1;
    state->started = 1;
    state->transition_active = 0;
    return AGXW_FIRMWARE_OK;
}

static int agxw_firmware_restart_fail(
    struct agxw_firmware_state *state,
    const struct agxw_firmware_ops *ops,
    int32_t platform_status)
{
    int32_t quiesce_status = ops->quiesce_rtkit(ops->context);

    state->platform_status = platform_status;
    state->started = 0;
    state->power_committed = 0;
    state->device_control_sent = 0;
    state->kick_firmware_sent = 0;
    state->init_published = 0;
    state->firmware_endpoint_started = 0;
    state->doorbell_endpoint_started = 0;
    state->rtkit_booted = (uint8_t)(quiesce_status == 0 ? 0u : 1u);
    state->release_status = quiesce_status;
    state->recovery_required = 1;
    state->transition_active = 0;
    return quiesce_status == 0 ? AGXW_FIRMWARE_ERR_PLATFORM
                                : AGXW_FIRMWARE_ERR_RECOVERY_REQUIRED;
}

int agxw_firmware_restart_retained(
    struct agxw_firmware_state *state,
    const struct agxw_firmware_ops *ops)
{
    int32_t status;

    if (state == NULL || ops == NULL)
        return AGXW_FIRMWARE_ERR_ARGUMENT;
    if (!agxw_firmware_ops_complete(ops))
        return AGXW_FIRMWARE_ERR_BACKEND_UNAVAILABLE;
    if (state->transition_active != 0u || state->initdata_ready == 0u ||
        state->heaps_ready == 0u || state->root_device_address == 0u)
        return AGXW_FIRMWARE_ERR_STATE;

    /* The platform has proved the previous ASC physically stopped and rebuilt
     * the retained graph. Normalize only firmware ownership; backing remains
     * continuously owned by this state across every failure below. */
    state->transition_active = 1;
    state->started = 0;
    state->rtkit_booted = 1;
    state->power_auto_enabled = 0;
    state->firmware_endpoint_started = 0;
    state->doorbell_endpoint_started = 0;
    state->init_published = 0;
    state->device_control_sent = 0;
    state->kick_firmware_sent = 0;
    state->power_committed = 0;
    state->platform_status = 0;
    state->release_status = 0;
    state->recovery_required = 1;

    status = ops->boot_rtkit(ops->context);
    if (status != 0)
        return agxw_firmware_restart_fail(state, ops, status);
    status = ops->enable_power_auto(ops->context);
    if (status != 0)
        return agxw_firmware_restart_fail(state, ops, status);
    state->power_auto_enabled = 1;
    status = ops->start_firmware_endpoint(ops->context);
    if (status != 0)
        return agxw_firmware_restart_fail(state, ops, status);
    state->firmware_endpoint_started = 1;
    status = ops->start_doorbell_endpoint(ops->context);
    if (status != 0)
        return agxw_firmware_restart_fail(state, ops, status);
    state->doorbell_endpoint_started = 1;
    status = ops->send_init(
        ops->context, state->root_device_address);
    if (status != 0)
        return agxw_firmware_restart_fail(state, ops, status);
    state->init_published = 1;
    status = ops->send_device_control_doorbell(ops->context);
    if (status != 0)
        return agxw_firmware_restart_fail(state, ops, status);
    state->device_control_sent = 1;
    status = ops->send_kick_firmware_doorbell(ops->context);
    if (status != 0)
        return agxw_firmware_restart_fail(state, ops, status);
    state->kick_firmware_sent = 1;
    status = ops->commit_power(ops->context);
    if (status != 0)
        return agxw_firmware_restart_fail(state, ops, status);
    state->power_committed = 1;
    state->started = 1;
    state->recovery_required = 0;
    state->transition_active = 0;
    return AGXW_FIRMWARE_OK;
}

int agxw_firmware_stop(struct agxw_firmware_state *state,
                       const struct agxw_firmware_ops *ops)
{
    int result;

    if (state == NULL || ops == NULL) {
        return AGXW_FIRMWARE_ERR_ARGUMENT;
    }
    if (!agxw_firmware_ops_complete(ops)) {
        return AGXW_FIRMWARE_ERR_BACKEND_UNAVAILABLE;
    }
    if (state->transition_active != 0u) {
        return AGXW_FIRMWARE_ERR_STATE;
    }
    if (state->started == 0u && state->initdata_ready == 0u &&
        state->heaps_ready == 0u && state->rtkit_booted == 0u) {
        return AGXW_FIRMWARE_OK;
    }

    state->transition_active = 1;
    result = agxw_firmware_release_owned(state, ops);
    state->transition_active = 0;
    return result;
}
