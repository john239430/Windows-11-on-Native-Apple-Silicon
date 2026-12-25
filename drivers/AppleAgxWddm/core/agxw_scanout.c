/* SPDX-License-Identifier: MIT */
/* See agxw_scanout.h for the two safety properties this file exists to hold. */

#include <string.h>

#include "agxw_scanout.h"

/* {B5E8A7C4-3D41-4A08-9C56-7E014414D15F} */
const struct agxw_guid agxw_scanout_guid_v1 = {
    0xb5e8a7c4, 0x3d41, 0x4a08,
    {0x9c, 0x56, 0x7e, 0x01, 0x44, 0x14, 0xd1, 0x5f}};

/* {72F0F898-E20D-495D-8A4F-6A5C9F5B1651} */
const struct agxw_guid agxw_scanout_guid_v2 = {
    0x72f0f898, 0xe20d, 0x495d,
    {0x8a, 0x4f, 0x6a, 0x5c, 0x9f, 0x5b, 0x16, 0x51}};

/* {C1D7A25B-9F34-4E6A-B0D2-3A8E5C7419F6} */
const struct agxw_guid agxw_scanout_guid_v3 = {
    0xc1d7a25b, 0x9f34, 0x4e6a,
    {0xb0, 0xd2, 0x3a, 0x8e, 0x5c, 0x74, 0x19, 0xf6}};

int agxw_scanout_guids_distinct(void)
{
    const struct agxw_guid *all[3] = {&agxw_scanout_guid_v1,
                                      &agxw_scanout_guid_v2,
                                      &agxw_scanout_guid_v3};
    unsigned i;
    unsigned j;

    for (i = 0; i < 3; i++) {
        for (j = i + 1; j < 3; j++) {
            if (memcmp(all[i], all[j], sizeof(struct agxw_guid)) == 0) {
                return -1;
            }
        }
    }
    return 0;
}

/*
 * Field offsets within struct apple_display_scanout_caps_v3, from
 * AppleDisplayGpuInterface.h. Read by offset rather than by including that
 * header, so this core stays free of a cross-driver build dependency; the km/
 * layer includes the real header and static-asserts these offsets, so a change
 * on their side is a build failure here rather than a misread field.
 *
 *   uint32_t version, width, height, stride, format, dart_page_size,
 *            supports_surface_switch, completion_source, retirement_model,
 *            supports_vsync, completion_max_irql, max_outstanding_presents;
 *   uint64_t frame_period_ns, dva_window_base, dva_window_size;
 */
#define AGXW_CAPS_OFF_COMPLETION_SOURCE 28u
#define AGXW_CAPS_OFF_RETIREMENT_MODEL 32u
#define AGXW_CAPS_OFF_COMPLETION_MAX_IRQL 40u
#define AGXW_CAPS_OFF_MAX_OUTSTANDING 44u
#define AGXW_CAPS_MIN_BYTES 48u

/* KIRQL PASSIVE_LEVEL. Anything above it means our callback can be invoked at
 * raised IRQL. */
#define AGXW_KIRQL_PASSIVE 0u

static uint32_t read_u32(const void *base, uint32_t offset)
{
    uint32_t value;

    memcpy(&value, (const unsigned char *)base + offset, sizeof(value));
    return value;
}

int agxw_scanout_policy_from_caps(const void *caps, uint32_t reply_bytes,
                                  int32_t query_status,
                                  struct agxw_scanout_policy *out_policy)
{
    uint32_t completion_source;
    uint32_t retirement_model;
    uint32_t max_irql;
    uint32_t max_outstanding;

    if (out_policy == NULL) {
        return -1;
    }

    /*
     * The conservative policy, and the ONLY thing written on any path that
     * cannot positively establish otherwise. Note completion_may_be_dispatch_level
     * is conservatively TRUE: assuming PASSIVE_LEVEL and being wrong means
     * touching pageable memory or taking a passive lock at DISPATCH, which
     * bugchecks. Assuming DISPATCH and being wrong costs nothing.
     */
    out_policy->may_double_buffer = 0;
    out_policy->requires_quiesce_for_retirement = 1;
    out_policy->has_present_completion = 0;
    out_policy->completion_may_be_dispatch_level = 1;
    out_policy->max_outstanding_presents = 1;

    if (caps == NULL || query_status != 0 || reply_bytes < AGXW_CAPS_MIN_BYTES) {
        /* A failed, absent or short reply reads as no capability. This is
         * property 2 and it is the whole reason the display side encodes every
         * capability so that zero is the conservative value. */
        return 0;
    }

    completion_source = read_u32(caps, AGXW_CAPS_OFF_COMPLETION_SOURCE);
    retirement_model = read_u32(caps, AGXW_CAPS_OFF_RETIREMENT_MODEL);
    max_irql = read_u32(caps, AGXW_CAPS_OFF_COMPLETION_MAX_IRQL);
    max_outstanding = read_u32(caps, AGXW_CAPS_OFF_MAX_OUTSTANDING);

    out_policy->has_present_completion =
        (completion_source != AGXW_SCANOUT_COMPLETION_NONE) ? 1u : 0u;

    /*
     * Double buffering is safe only when retirement is observable without the
     * panel power cycle -- i.e. completion-generation retirement AND an actual
     * completion source to advance the generation. Either alone is not enough:
     * a completion source with quiesce retirement still cannot prove a specific
     * buffer left the panel, and generation retirement with no completions
     * never advances.
     */
    out_policy->requires_quiesce_for_retirement = (uint8_t)(
        (retirement_model == AGXW_SCANOUT_RETIREMENT_COMPLETION_GENERATION) ? 0u
                                                                            : 1u);
    out_policy->may_double_buffer =
        (out_policy->has_present_completion &&
         !out_policy->requires_quiesce_for_retirement)
            ? 1u
            : 0u;

    /*
     * Only a POSITIVE statement of PASSIVE_LEVEL relaxes this -- and a zero in
     * a zeroed struct is not a positive statement of anything.
     *
     * The distinguisher is has_present_completion: if there is no completion
     * source then no callback will ever be delivered, so a reported IRQL is
     * meaningless and must not be read as a promise. This also keeps the
     * zeroed-caps reading identical whether the reply was short (early return
     * above) or full-length-but-empty (here), which the host tests check
     * directly -- they caught this exact inconsistency.
     */
    out_policy->completion_may_be_dispatch_level = (uint8_t)(
        (out_policy->has_present_completion && max_irql <= AGXW_KIRQL_PASSIVE)
            ? 0u
            : 1u);

    out_policy->max_outstanding_presents =
        (max_outstanding == 0) ? 1u : max_outstanding;
    return 0;
}

uint32_t agxw_scanout_negotiation_order(enum agxw_scanout_version *out,
                                        uint32_t capacity)
{
    static const enum agxw_scanout_version order[3] = {
        AGXW_SCANOUT_V3, AGXW_SCANOUT_V2, AGXW_SCANOUT_V1};
    uint32_t count = 0;
    uint32_t i;

    if (out == NULL) {
        return 0;
    }
    for (i = 0; i < 3 && i < capacity; i++) {
        out[count++] = order[i];
    }
    return count;
}

uint32_t agxw_display_flip_before_refill(uint32_t standard_state, int producer_mode,
                                         int park_expired, uint32_t *cause)
{
    uint32_t none = AGXW_DISPLAY_CWRC_NONE;

    if (cause == NULL)
        cause = &none;
    *cause = AGXW_DISPLAY_CWRC_NONE;
    /* Producer S1 (D3), in this order: (d) completes at once; (a) only in
     * producer mode; a live write set parks, until the deadline; else the
     * refill. Another allocation goes to the refill as before. */
    if ((standard_state & AGXW_DISPLAY_STANDARD_PRIMARY) == 0u)
        return AGXW_DISPLAY_FLIP_REFILL;
    if ((standard_state & AGXW_DISPLAY_STANDARD_QUARANTINED) != 0u) {
        *cause = AGXW_DISPLAY_CWRC_QUARANTINED;
        return AGXW_DISPLAY_FLIP_RETAIN;
    }
    if ((standard_state & AGXW_DISPLAY_STANDARD_CPU_WRITE_FAILED) != 0u) {
        *cause = AGXW_DISPLAY_CWRC_CPU_WRITE_FAILED;
        return AGXW_DISPLAY_FLIP_RETAIN;
    }
    if ((standard_state & AGXW_DISPLAY_STANDARD_NEVER_WRITTEN) != 0u && producer_mode) {
        *cause = AGXW_DISPLAY_CWRC_NEVER_WRITTEN;
        return AGXW_DISPLAY_FLIP_RETAIN;
    }
    if ((standard_state & AGXW_DISPLAY_STANDARD_WRITE_LIVE) != 0u) {
        if (!park_expired)
            return AGXW_DISPLAY_FLIP_PARK_WRITE;
        *cause = AGXW_DISPLAY_CWRC_EXPIRED;
        return AGXW_DISPLAY_FLIP_RETAIN;
    }
    return AGXW_DISPLAY_FLIP_REFILL;
}

uint32_t agxw_display_flip_after_refill(uint32_t standard_state, uint32_t outcome,
                                        int park_expired, uint32_t *cause)
{
    uint32_t none = AGXW_DISPLAY_CWRC_NONE;
    int standard = (standard_state & AGXW_DISPLAY_STANDARD_PRIMARY) != 0u;

    if (cause == NULL)
        cause = &none;
    *cause = AGXW_DISPLAY_CWRC_NONE;
    switch (outcome) {
    case AGXW_DISPLAY_REFILL_COPIED:
        return AGXW_DISPLAY_FLIP_REFILL;
    case AGXW_DISPLAY_REFILL_VIEW_REFUSED:
        /* S1 (b) for a standard primary; L2 for any other view: it can never
         * be scanned, so its flip completes without new pixels. */
        *cause = standard ? AGXW_DISPLAY_CWRC_SIZE_MISMATCH : AGXW_DISPLAY_CWRC_NOT_SCANNABLE;
        return AGXW_DISPLAY_FLIP_RETAIN;
    case AGXW_DISPLAY_REFILL_SLOTS_BUSY:
        if (!standard)
            return AGXW_DISPLAY_FLIP_DROP;
        if (!park_expired)
            return AGXW_DISPLAY_FLIP_PARK_SLOTS;
        *cause = AGXW_DISPLAY_CWRC_EXPIRED;
        return AGXW_DISPLAY_FLIP_RETAIN;
    default:
        return AGXW_DISPLAY_FLIP_DROP;
    }
}

uint32_t agxw_display_park_decide(uint32_t parked_cause, uint64_t parked_generation,
                                  int64_t parked_deadline, uint64_t generation, int64_t now,
                                  int64_t *deadline_out)
{
    int64_t ignored;

    if (deadline_out == NULL)
        deadline_out = &ignored;
    /* Producer S1 (I1.5): one deadline per generation, whatever the cause. */
    if (parked_cause == 0u || parked_generation != generation) {
        *deadline_out = now + AGXW_DISPLAY_PARK_BOUND_100NS;
        return AGXW_DISPLAY_PARK_NEW;
    }
    *deadline_out = parked_deadline;
    return now >= parked_deadline ? AGXW_DISPLAY_PARK_EXPIRED : AGXW_DISPLAY_PARK_WAIT;
}

int agxw_display_retained_allowed(uint32_t cause, int direct_surface_cached)
{
    /* R1 (the coordinator's decision): a retained completion tells Windows
     * the flip's surface is on screen while the DCP keeps scanning what it
     * scans. Only when that can only be a pool snapshot slot; otherwise every
     * cause takes the drop, and S1's completion bound is given up there. */
    if (cause == AGXW_DISPLAY_CWRC_NONE)
        return 0;
    return !direct_surface_cached;
}

int agxw_display_park_tail_requeue(int live, uint32_t parked_cause, uint64_t parked_generation,
                                   uint64_t held_generation, int64_t parked_deadline, int64_t now,
                                   int timer_fired)
{
    /* R2: the timer's wake can be lost in the queue's compare-and-swap while
     * a pass runs; the tail, after it cleared WorkQueued, queues the pass the
     * wake would have. Part 4: only for the park this pass parked or re-parked
     * (its flip is the oldest READY one, which the next pass takes again);
     * never for park state left from another flip. One extra pass at most:
     * that pass expires or re-arms. */
    if (!live || parked_cause == 0u || held_generation == 0u ||
        parked_generation != held_generation)
        return 0;
    return timer_fired || now >= parked_deadline;
}

static uint32_t agxw_display_park_end_for_cause(uint32_t cause)
{
    if (cause == AGXW_DISPLAY_CWRC_EXPIRED)
        return AGXW_DISPLAY_PARK_END_EXPIRED;
    if (cause == AGXW_DISPLAY_CWRC_QUARANTINED || cause == AGXW_DISPLAY_CWRC_CPU_WRITE_FAILED)
        return AGXW_DISPLAY_PARK_END_LOSS;
    return AGXW_DISPLAY_PARK_END_OTHER;
}

uint32_t agxw_display_park_end_for_exit(uint32_t exit_kind, uint32_t cause)
{
    /* Part 4: a park never outlives its flip. Only a flip that stays queued
     * READY keeps it; every way of leaving ends it, an unknown one too. */
    switch (exit_kind) {
    case AGXW_DISPLAY_FLIP_EXIT_HELD:
        return AGXW_DISPLAY_PARK_END_KEEP;
    case AGXW_DISPLAY_FLIP_EXIT_COPIED:
        return AGXW_DISPLAY_PARK_END_COPIED;
    case AGXW_DISPLAY_FLIP_EXIT_COMPLETED:
    case AGXW_DISPLAY_FLIP_EXIT_DROPPED:
        return agxw_display_park_end_for_cause(cause);
    default:
        return AGXW_DISPLAY_PARK_END_OTHER;
    }
}
