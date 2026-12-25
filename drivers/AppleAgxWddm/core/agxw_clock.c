/* SPDX-License-Identifier: MIT */

#include "agxw_clock.h"
#include "agxw_contract.h"

#include <stddef.h>

#include "agx_time.h"

int agxw_clock_ticks_to_ns(
    uint64_t architectural_frequency_hz,
    uint64_t architectural_counter,
    uint64_t *gpu_timestamp_ns)
{
    if (gpu_timestamp_ns == NULL)
        return AGXW_CLOCK_ERR_ARGUMENT;
    if (architectural_frequency_hz == AGXW_GPU_TIMESTAMP_FREQUENCY_HZ) {
        *gpu_timestamp_ns = architectural_counter;
        return AGXW_CLOCK_OK;
    }
    if (architectural_frequency_hz == NTASI_AGX_T6020_COUNTER_HZ) {
        if (ntasi_agx_t6020_ticks_to_ns(
                architectural_counter, gpu_timestamp_ns) !=
            NTASI_AGX_TIME_OK)
            return AGXW_CLOCK_ERR_OVERFLOW;
        return AGXW_CLOCK_OK;
    }
    return AGXW_CLOCK_ERR_FREQUENCY;
}

int agxw_clock_calibrate_t6020(
    uint32_t node_ordinal,
    uint32_t engine_ordinal,
    uint64_t architectural_frequency_hz,
    uint64_t architectural_counter,
    uint64_t qpc_before,
    uint64_t qpc_after,
    struct agxw_clock_calibration *calibration)
{
    struct agxw_clock_calibration next;
    int time_status;

    if (calibration == NULL)
        return AGXW_CLOCK_ERR_ARGUMENT;
    if (node_ordinal >= AGXW_NODE_COUNT || engine_ordinal != 0u)
        return AGXW_CLOCK_ERR_TOPOLOGY;
    if (qpc_after < qpc_before)
        return AGXW_CLOCK_ERR_CPU_COUNTER;

    next.gpu_frequency_hz = AGXW_GPU_TIMESTAMP_FREQUENCY_HZ;
    time_status = agxw_clock_ticks_to_ns(
        architectural_frequency_hz, architectural_counter,
        &next.gpu_clock_counter);
    if (time_status != AGXW_CLOCK_OK)
        return time_status;

    /* qpc_before + qpc_after can overflow.  This form cannot because the
     * subtraction is ordered and the result remains within the endpoints. */
    next.cpu_clock_counter =
        qpc_before + ((qpc_after - qpc_before) / UINT64_C(2));
    *calibration = next;
    return AGXW_CLOCK_OK;
}
