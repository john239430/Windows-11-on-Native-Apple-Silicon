/* SPDX-License-Identifier: MIT */

/*
 * Hibernation (S4) policy for AppleNvme, kept free of WDK types so the host
 * tests can drive every decision.
 *
 * Windows writes hiberfil.sys through a second copy of this miniport (the
 * hiber dump stack, StorPort DumpMode HIBER) and reads the tail of the image
 * at resume through the same copy (DumpMode RESUME). Both run polled above
 * PASSIVE_LEVEL exactly like the crash-dump copy, so they share its bring-up.
 * Everything here is opt-in: without the "hiber=1" DriverParameter token the
 * driver refuses both modes and its D3 path is unchanged.
 */

#ifndef NTASI_APPLE_NVME_HIBERNATE_CORE_H
#define NTASI_APPLE_NVME_HIBERNATE_CORE_H

#include <stdbool.h>
#include <stdint.h>

#include "AppleNvmeScsiPolicyCore.h"

/* PORT_CONFIGURATION_INFORMATION.DumpMode values (storport.h). */
#define NTASI_APPLE_NVME_DUMP_MODE_NONE        0u
#define NTASI_APPLE_NVME_DUMP_MODE_CRASH       1u
#define NTASI_APPLE_NVME_DUMP_MODE_HIBER       2u
#define NTASI_APPLE_NVME_DUMP_MODE_MARK_MEMORY 3u
#define NTASI_APPLE_NVME_DUMP_MODE_RESUME      4u

enum ntasi_apple_nvme_dump_class {
    /* The normal PnP-started miniport. */
    NTASI_APPLE_NVME_DUMP_CLASS_LIVE = 0,
    /* StorPort's marking pass: retain DumpRegion, touch no hardware. */
    NTASI_APPLE_NVME_DUMP_CLASS_MARK_MEMORY,
    /* Crash, hibernate and resume: polled, synchronous image I/O. */
    NTASI_APPLE_NVME_DUMP_CLASS_IO,
    NTASI_APPLE_NVME_DUMP_CLASS_UNSUPPORTED,
};

enum ntasi_apple_nvme_dump_class ntasi_apple_nvme_dump_classify(uint8_t mode);

/* True for HIBER and RESUME, the two modes gated by the opt-in. */
bool ntasi_apple_nvme_dump_mode_is_hibernate(uint8_t mode);

/* Short name for logs ("live", "crash", "hiber", "mark", "resume", "?"). */
const char *ntasi_apple_nvme_dump_mode_name(uint8_t mode);

/* True when the ';'-separated argument string has the exact token hiber=1. */
bool ntasi_apple_nvme_hiber_opt_in(const char *arguments);

/*
 * Context the live miniport hands to its dump copies through
 * PORT_CONFIGURATION_INFORMATION.MiniportDumpData. The dump copy cannot read
 * the registry (it runs above PASSIVE_LEVEL) and StorPort may not give it the
 * service's DriverParameter, so the LBA fence travels here. The dump copy
 * trusts it only after the magic, version, size and checksum all match.
 */
#define NTASI_APPLE_NVME_DUMP_CONTEXT_MAGIC   0x50444e41u /* "ANDP" */
#define NTASI_APPLE_NVME_DUMP_CONTEXT_VERSION 1u
#define NTASI_APPLE_NVME_DUMP_CONTEXT_FLAG_HIBER 0x1u

struct ntasi_apple_nvme_dump_context {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t flags;
    struct ntasi_apple_nvme_scsi_policy policy;
    uint32_t checksum; /* FNV-1a over every byte before this field */
    uint32_t reserved;
};

void ntasi_apple_nvme_dump_context_seal(
    struct ntasi_apple_nvme_dump_context *context,
    const struct ntasi_apple_nvme_scsi_policy *policy,
    bool hiber_opt_in);

bool ntasi_apple_nvme_dump_context_valid(
    const struct ntasi_apple_nvme_dump_context *context);

enum ntasi_apple_nvme_dump_fence_source {
    NTASI_APPLE_NVME_DUMP_FENCE_NONE = 0,
    NTASI_APPLE_NVME_DUMP_FENCE_ARGUMENTS,
    NTASI_APPLE_NVME_DUMP_FENCE_CONTEXT,
};

enum ntasi_apple_nvme_dump_policy_status {
    NTASI_APPLE_NVME_DUMP_POLICY_OK = 0,
    NTASI_APPLE_NVME_DUMP_POLICY_ERR_ARGUMENT = -1,
    /* HIBER/RESUME without hiber=1 in the arguments or the context. */
    NTASI_APPLE_NVME_DUMP_POLICY_ERR_NOT_OPTED_IN = -2,
    /* HIBER/RESUME without a write fence: never write the disk unfenced. */
    NTASI_APPLE_NVME_DUMP_POLICY_ERR_NO_FENCE = -3,
};

/*
 * Pick the policy a dump copy runs with.
 *
 * - A fence in the dump copy's own arguments wins (write ranges or readonly).
 * - Otherwise a valid context that carries the hibernate opt-in supplies it.
 *   A context without the opt-in is ignored, so crash dumps behave exactly as
 *   before unless the user opted in.
 * - HIBER and RESUME additionally need the opt-in and a write fence.
 *
 * `context` must already have passed ntasi_apple_nvme_dump_context_valid(), or
 * be NULL.
 */
int ntasi_apple_nvme_dump_policy_select(
    uint8_t dump_mode,
    const struct ntasi_apple_nvme_scsi_policy *argument_policy,
    bool argument_hiber_opt_in,
    const struct ntasi_apple_nvme_dump_context *context,
    struct ntasi_apple_nvme_scsi_policy *out,
    enum ntasi_apple_nvme_dump_fence_source *source,
    bool *hiber_opt_in);

enum ntasi_apple_nvme_power_down_action {
    /* Nothing to do: a dump copy, or hardware that never started. */
    NTASI_APPLE_NVME_POWER_DOWN_NONE = 0,
    /* The existing full stop: RTKit sleep, ASC stop, SART close. */
    NTASI_APPLE_NVME_POWER_DOWN_STOP,
    /*
     * Hibernate: flush and stop only the NVMe front end. RTKit, the ASC run
     * bit and every SART grant stay live, which is the state Mu hands over at
     * ExitBootServices and the state the hiber copy's bring-up requires.
     */
    NTASI_APPLE_NVME_POWER_DOWN_HIBERNATE_QUIESCE,
};

/* STOR_POWER_ACTION values (storport.h), mirrored for host-testability. */
#define NTASI_APPLE_NVME_POWER_ACTION_NONE           0u
#define NTASI_APPLE_NVME_POWER_ACTION_RESERVED       1u
#define NTASI_APPLE_NVME_POWER_ACTION_SLEEP          2u
#define NTASI_APPLE_NVME_POWER_ACTION_HIBERNATE      3u
#define NTASI_APPLE_NVME_POWER_ACTION_SHUTDOWN       4u
#define NTASI_APPLE_NVME_POWER_ACTION_SHUTDOWN_RESET 5u
#define NTASI_APPLE_NVME_POWER_ACTION_SHUTDOWN_OFF   6u
#define NTASI_APPLE_NVME_POWER_ACTION_WARM_EJECT     7u

/*
 * True when an adapter D1/D2/D3 transition should keep RTKit/ASC/SART warm
 * (under hiber=1) rather than halting the coprocessor and closing all SART
 * grants: S4 Hibernate, Modern Standby / Sleep, and runtime D3 (None).
 * Explicit S5 shutdown / reboot / warm-eject still run full StopHardware().
 */
bool ntasi_apple_nvme_power_action_preserves_coprocessor(uint32_t power_action);

enum ntasi_apple_nvme_power_down_action ntasi_apple_nvme_power_down_action(
    bool hiber_opt_in,
    bool power_action_is_hibernate,
    bool dump_io,
    bool hardware_ready);

enum ntasi_apple_nvme_power_up_action {
    /* The full bring-up (warm adoption of a live coprocessor, or cold). */
    NTASI_APPLE_NVME_POWER_UP_FULL_START = 0,
    /*
     * The hibernation was aborted before power-off: the coprocessor this
     * driver booted is still running and its own pool grant is still armed,
     * so only the NVMe front end needs restarting.
     */
    NTASI_APPLE_NVME_POWER_UP_RESTART_IN_PLACE,
};

/*
 * `own_pool_grant_armed` must come from the SART registers, which a power
 * cycle clears: after a real resume Mu hands over its own grants, never this
 * driver's pool, so a live coprocessor alone cannot tell the two cases apart.
 */
enum ntasi_apple_nvme_power_up_action ntasi_apple_nvme_power_up_action(
    bool hibernate_quiesced,
    bool cpu_running,
    bool boot_status_ok,
    bool own_pool_grant_armed);

#endif
