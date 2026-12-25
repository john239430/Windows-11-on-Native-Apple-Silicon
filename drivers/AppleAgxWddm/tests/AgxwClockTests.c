/* SPDX-License-Identifier: MIT */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "agx_time.h"
#include "agxw_clock.h"
#include "agxw_contract.h"

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "agxw-clock: FAIL: %s\n", message);
        exit(1);
    }
}

static struct agxw_clock_calibration poison(void)
{
    struct agxw_clock_calibration value = {
        UINT64_C(0x1111111111111111),
        UINT64_C(0x2222222222222222),
        UINT64_C(0x3333333333333333),
    };
    return value;
}

static void check_unchanged(
    const struct agxw_clock_calibration *value,
    const char *message)
{
    check(value->gpu_frequency_hz == UINT64_C(0x1111111111111111) &&
              value->gpu_clock_counter == UINT64_C(0x2222222222222222) &&
              value->cpu_clock_counter == UINT64_C(0x3333333333333333),
          message);
}

int main(void)
{
    struct agxw_clock_calibration out = poison();
    uint64_t max_convertible_raw =
        (UINT64_MAX / NTASI_AGX_T6020_TIME_NUMERATOR) *
            NTASI_AGX_T6020_TIME_DENOMINATOR +
        (NTASI_AGX_T6020_TIME_DENOMINATOR - 1u);

    check(agxw_clock_calibrate_t6020(
              0u, 0u, NTASI_AGX_T6020_COUNTER_HZ,
              NTASI_AGX_T6020_COUNTER_HZ, 100u, 106u, &out) ==
              AGXW_CLOCK_OK,
          "one-second sample accepted");
    check(out.gpu_frequency_hz == AGXW_GPU_TIMESTAMP_FREQUENCY_HZ,
          "AGX command timestamp domain is 1 GHz");
    check(out.gpu_clock_counter == UINT64_C(1000000000),
          "24 MHz physical counter converts to command nanoseconds");
    check(out.cpu_clock_counter == 103u,
          "CPU association is the bracketing QPC midpoint");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              0u, 0u, NTASI_AGX_T6020_COUNTER_HZ, 0u,
              UINT64_MAX - 4u, UINT64_MAX, &out) == AGXW_CLOCK_OK,
          "midpoint remains defined near UINT64_MAX");
    check(out.cpu_clock_counter == UINT64_MAX - 2u,
          "midpoint calculation does not overflow");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              AGXW_NODE_VIDEO_DECODE, 0u, NTASI_AGX_T6020_COUNTER_HZ,
              NTASI_AGX_T6020_COUNTER_HZ, 100u, 106u, &out) ==
              AGXW_CLOCK_OK,
          "video decode node accepted");
    check(out.gpu_clock_counter == UINT64_C(1000000000),
          "video decode node timestamp matches");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              AGXW_NODE_VIDEO_ENCODE, 0u, NTASI_AGX_T6020_COUNTER_HZ,
              NTASI_AGX_T6020_COUNTER_HZ, 100u, 106u, &out) ==
              AGXW_CLOCK_OK,
          "video encode node accepted");
    check(out.gpu_clock_counter == UINT64_C(1000000000),
          "video encode node timestamp matches");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              AGXW_NODE_COPY, 0u, NTASI_AGX_T6020_COUNTER_HZ,
              NTASI_AGX_T6020_COUNTER_HZ, 100u, 106u, &out) ==
              AGXW_CLOCK_OK,
          "copy node accepted");
    check(out.gpu_clock_counter == UINT64_C(1000000000),
          "copy node timestamp matches");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              AGXW_NODE_VIDEO_PROCESSING, 0u, NTASI_AGX_T6020_COUNTER_HZ,
              NTASI_AGX_T6020_COUNTER_HZ, 100u, 106u, &out) ==
              AGXW_CLOCK_OK,
          "video processing node accepted");
    check(out.gpu_clock_counter == UINT64_C(1000000000),
          "video processing node timestamp matches");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              AGXW_NODE_COUNT, 0u, NTASI_AGX_T6020_COUNTER_HZ, 0u, 0u, 0u,
              &out) == AGXW_CLOCK_ERR_TOPOLOGY,
          "unknown node rejected");
    check_unchanged(&out, "topology failure does not publish a sample");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              0u, 1u, NTASI_AGX_T6020_COUNTER_HZ, 0u, 0u, 0u,
              &out) == AGXW_CLOCK_ERR_TOPOLOGY,
          "unknown engine rejected");
    check_unchanged(&out, "engine failure does not publish a sample");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              0u, 0u, NTASI_AGX_T6020_COUNTER_HZ + 1u,
              0u, 0u, 0u, &out) == AGXW_CLOCK_ERR_FREQUENCY,
          "unexpected architectural frequency rejected");
    check_unchanged(&out, "frequency failure does not publish a sample");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              0u, 0u, NTASI_AGX_T6020_COUNTER_HZ,
              0u, 10u, 9u, &out) == AGXW_CLOCK_ERR_CPU_COUNTER,
          "regressing QPC bracket rejected");
    check_unchanged(&out, "QPC failure does not publish a sample");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              0u, 0u, NTASI_AGX_T6020_COUNTER_HZ,
              max_convertible_raw + 1u, 0u, 0u, &out) ==
              AGXW_CLOCK_ERR_OVERFLOW,
          "unconvertible physical counter rejected");
    check_unchanged(&out, "overflow does not publish a sample");

    out = poison();
    check(agxw_clock_calibrate_t6020(
              0u, 0u, AGXW_GPU_TIMESTAMP_FREQUENCY_HZ,
              UINT64_C(123456789012345), 200u, 206u, &out) ==
              AGXW_CLOCK_OK,
          "M5 1-GHz physical counter accepted");
    check(out.gpu_frequency_hz == AGXW_GPU_TIMESTAMP_FREQUENCY_HZ,
          "M5 AGX command timestamp domain is 1 GHz");
    check(out.gpu_clock_counter == UINT64_C(123456789012345),
          "1-GHz physical counter maps 1:1 to nanoseconds");
    check(out.cpu_clock_counter == 203u,
          "M5 CPU association is the bracketing QPC midpoint");

    check(agxw_clock_calibrate_t6020(
              0u, 0u, NTASI_AGX_T6020_COUNTER_HZ,
              0u, 0u, 0u, NULL) == AGXW_CLOCK_ERR_ARGUMENT,
          "NULL output rejected");

    puts("agxw-clock: PASS");
    return 0;
}
