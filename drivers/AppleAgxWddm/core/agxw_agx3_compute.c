/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of the M5 application compute path of public Linux
 * drivers/gpu/drm/asahi/m5 at e50ba38b24140fc0751b811ea093c8f843bcec76, MIT
 * option (see agxw_agx3_compute.h for the file and line map). Every check keeps
 * the Rust order; FAILURE-MODES-g17-compute.md names each rule. */
#include "agxw_agx3_compute.h"
#include "agxw_agx3_uapi.h"
#include <string.h>

#define SAMPLER_SIZE UINT64_C(8)
#define MAX_SAMPLERS 1024u
#define COMPUTE_SIZE AGXW_G17_UAPI_COMPUTE_SIZE
#define G18_COMPUTE_SIZE AGXW_G17_UAPI_G18_COMPUTE_SIZE
#define TS_COPIES AGXW_G17_UAPI_COMPUTE_TIMESTAMP_COPIES
#define SCS_LAYOUT AGXW_G17_UAPI_COMPUTE_SCS_LAYOUT
#define PRIOR_VDM AGXW_G17_UAPI_COMPUTE_PRIOR_VDM
#define PRIOR_CDM AGXW_G17_UAPI_COMPUTE_PRIOR_CDM
#define UNSUPPORTED AGXW_G17_UAPI_COMPUTE_UNSUPPORTED
#define ADD3 AGXW_G17_COMPUTE_G17P_ADD3_PROOF
#define ADD3_BYTES AGXW_G17_COMPUTE_G17P_ADD3_BUFFER_BYTES
#define ADMITTED_FLAGS AGXW_G17_COMPUTE_ADMITTED_FLAGS
#define COMPUTE_SIGNALS_STRIDE 0x200u
#define COMPUTE_SCHED_STRIDE 0x400u
#define COMPUTE_KICK_STRIDE 0x80u
#define COMPUTE_TIMESTAMPS_OFF 0x100u

_Static_assert(AGXW_G17_COMPUTE_MAX_INFLIGHT == 8u, "compute pipeline depth");
_Static_assert(0x4000u + AGXW_G17_COMPUTE_MAX_INFLIGHT * COMPUTE_SCHED_STRIDE <= 0x8000u,
               "compute schedulers must not overlap ZERO page");
_Static_assert(AGXW_G17_COMPUTE_SIGNALS + AGXW_G17_COMPUTE_SIGNALS_OBJECT_BYTES <=
                   AGXW_G17_COMPUTE_DESC_RING,
               "compute desc_ring high VA must follow SIGNALS");
_Static_assert(AGXW_G17_COMPUTE_DESC_RING + AGXW_G17_COMPUTE_DESC_RING_BYTES <=
                   UINT64_C(0xfffffc20c0788000),
               "compute desc_ring high VA must fit below initdata");
_Static_assert(AGXW_G17_COMPUTE_DESC_LOW + AGXW_G17_COMPUTE_DESCRIPTOR_OBJECT_BYTES <=
                   AGXW_G17_COMPUTE_DESC_RING_LOW,
               "compute desc_ring low VA must follow DESC_LOW");
_Static_assert(AGXW_G17_COMPUTE_DESC_RING_LOW + AGXW_G17_COMPUTE_DESC_RING_BYTES <=
                   UINT64_C(0x70005f0000),
               "compute desc_ring low VA must fit below render ENTRY_LOW");
_Static_assert(AGXW_G17_COMPUTE_MAX_INFLIGHT * COMPUTE_SIGNALS_STRIDE <=
                   AGXW_G17_COMPUTE_SIGNALS_OBJECT_BYTES,
               "compute per-slot signals must fit in 16 KiB signals object");
_Static_assert(AGXW_G17_COMPUTE_CONFIG + 0x200u +
                       AGXW_G17_COMPUTE_MAX_INFLIGHT * COMPUTE_KICK_STRIDE <=
                   AGXW_G17_COMPUTE_CONTROL,
               "compute per-slot kicks must fit before CONTROL");

#define QUEUE_ID AGXW_G17_COMPUTE_QUEUE_ID
#define GRAPH AGXW_G17_COMPUTE_GRAPH
#define POINTERS AGXW_G17_COMPUTE_POINTERS
#define ITEMS AGXW_G17_COMPUTE_ITEMS
#define CONFIG AGXW_G17_COMPUTE_CONFIG
#define CONTROL AGXW_G17_COMPUTE_CONTROL
#define LIST AGXW_G17_COMPUTE_LIST
#define ENTRY AGXW_G17_COMPUTE_ENTRY
#define ENTRY_LOW AGXW_G17_COMPUTE_ENTRY_LOW
#define DESC AGXW_G17_COMPUTE_DESC
#define DESC_LOW AGXW_G17_COMPUTE_DESC_LOW
#define DESC_RING AGXW_G17_COMPUTE_DESC_RING
#define DESC_RING_LOW AGXW_G17_COMPUTE_DESC_RING_LOW
#define DESC_SLOT_BYTES AGXW_G17_COMPUTE_DESC_SLOT_BYTES
#define SCHEDULER AGXW_G17_COMPUTE_SCHEDULER
#define ZERO AGXW_G17_COMPUTE_ZERO
#define SIGNALS AGXW_G17_COMPUTE_SIGNALS
#define POINTER_COUNT AGXW_G17_GRAPHICS_POINTER_COUNT

/* The header struct Mesa sends (asahi_drm.h drm_asahi_cmd_compute up to ts). */
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, cdm_ctrl_stream_base) == 0x08, "base");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, cdm_ctrl_stream_end) == 0x10, "end");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, sampler_heap) == 0x18, "heap");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, helper) == 0x20, "helper");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, ts) == 0x30, "ts");
_Static_assert(sizeof(struct ntasi_kmd_uapi_cmd_compute) == TS_COPIES, "ts_end_copies");
/* application_compute.rs: `const _: () = assert!(CONFIG + 0x300 <= CONTROL);` */
_Static_assert(CONFIG + 0x300u <= CONTROL, "config");
_Static_assert(CONFIG == 0xa800u, "config offset");
_Static_assert(LIST == UINT64_C(0xfffffc20c0090000), "list");
_Static_assert(SIGNALS == UINT64_C(0xfffffc20c0410000), "signals");

static uint32_t get32(const uint8_t *p, size_t o)
{
    return (uint32_t)p[o] | ((uint32_t)p[o + 1u] << 8) | ((uint32_t)p[o + 2u] << 16) |
           ((uint32_t)p[o + 3u] << 24);
}

static uint64_t get64(const uint8_t *p, size_t o)
{
    return (uint64_t)get32(p, o) | ((uint64_t)get32(p, o + 4u) << 32);
}

static void put16(uint8_t *p, size_t o, uint16_t v)
{
    p[o] = (uint8_t)v;
    p[o + 1u] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, size_t o, uint32_t v)
{
    for (size_t i = 0; i < 4u; i++)
        p[o + i] = (uint8_t)(v >> (8u * i));
}

static void put64(uint8_t *p, size_t o, uint64_t v)
{
    for (size_t i = 0; i < 8u; i++)
        p[o + i] = (uint8_t)(v >> (8u * i));
}

static int all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0u)
            return 0;
    return 1;
}

static int checked_add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b > UINT64_MAX - a)
        return -1;
    *out = a + b;
    return 0;
}

static int checked_mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0u && b > UINT64_MAX / a)
        return -1;
    *out = a * b;
    return 0;
}

static int checked_pages_u64(uint64_t value, uint64_t size, uint64_t *out)
{
    uint64_t sum = 0u;
    if (size == 0u || checked_add_u64(value, size - 1u, &sum) != 0)
        return -1;
    *out = sum / size;
    return 0;
}

/* OperandState layout selector (Linux g17/fw/compute.rs:201-251). */
static void compute_operand_layout(uint32_t clusters, uint32_t cores_per_cluster,
                                   uint64_t *bank_bytes, uint64_t *tail_off,
                                   uint64_t *total_size)
{
    uint64_t bank = UINT64_C(0xf000);
    uint64_t tail = UINT64_C(0x1f000);
    uint64_t size = UINT64_C(0x20000);

    if (clusters >= 8u)
    {
        bank = UINT64_C(0x78000);
        tail = UINT64_C(0xf4800);
        size = UINT64_C(0xf8000);
    }
    else if (clusters >= 4u)
    {
        bank = UINT64_C(0x3c000);
        tail = UINT64_C(0x7a800);
        size = UINT64_C(0x80000);
    }
    else if (clusters >= 2u)
    {
        bank = UINT64_C(0x1e000);
        tail = UINT64_C(0x3d800);
        size = UINT64_C(0x44000);
    }
    else if (cores_per_cluster == 6u)
    {
        bank = UINT64_C(0x9000);
        tail = UINT64_C(0x13000);
        size = UINT64_C(0x14000);
    }
    if (bank_bytes != NULL)
        *bank_bytes = bank;
    if (tail_off != NULL)
        *tail_off = tail;
    if (total_size != NULL)
        *total_size = size;
}

uint64_t agxw_g17_compute_operand_bytes(uint32_t clusters, uint32_t cores_per_cluster)
{
    uint64_t size = UINT64_C(0x20000);
    compute_operand_layout(clusters, cores_per_cluster, NULL, NULL, &size);
    return size;
}

/* Exact C port of Linux g17/fw/m5/render_demand.rs::RenderDemand::include_compute
 * + g17/render_resources.rs::M5Policy::plan_compute_scs, parameterized by
 * (clusters, cores_per_cluster) with J813 1x10 default. */
int agxw_g17_compute_plan_resources_ex(const uint8_t *payload, size_t bytes,
                                       uint64_t usc_capacity_bytes,
                                       uint32_t num_clusters, uint32_t cores_per_cluster,
                                       struct agxw_g17_compute_resource_plan *out)
{
    const uint64_t clusters = num_clusters != 0u ? (uint64_t)num_clusters : 1u;
    const uint64_t maximum = cores_per_cluster != 0u ? (uint64_t)cores_per_cluster : 10u;
    const uint64_t total = maximum;
    const uint64_t floor = 96u;
    const uint64_t resident_warps = 96u;
    const uint64_t shared_budget = 114688u;
    const uint64_t active_kicks = 2u;
    const size_t stride = sizeof(struct agxw_g17_uapi_compute_program);
    uint32_t max_primary = 0u, max_secondary = 0u, max_shared = 0u;
    uint32_t max_min_pages = 0u, max_pressure = 0u;

    if (out == NULL)
        return AGXW_G17_COMPUTE_EINVAL;
    memset(out, 0, sizeof(*out));
    if (bytes == 0u)
        return 0; /* empty list for flush-only M5 compute streams: leave out->valid = 0 */
    if (payload == NULL || (bytes % stride) != 0u)
        return AGXW_G17_COMPUTE_EINVAL;

    for (size_t off = 0u; off < bytes; off += stride)
    {
        const uint32_t primary_bytes = get32(payload, off + 0u);
        const uint32_t secondary_bytes = get32(payload, off + 4u);
        const uint32_t linked_bytes = get32(payload, off + 8u);
        const uint32_t min_primary_bytes = get32(payload, off + 12u);
        const uint32_t threadgroup_bytes = get32(payload, off + 16u);
        const uint32_t threads = get32(payload, off + 20u);
        const uint32_t flags = get32(payload, off + 24u);
        uint64_t sum_p = 0u, frame = 0u, secondary = 0u;
        uint64_t primary_large = 0u, secondary_large = 0u, p_small = 0u, s_small = 0u;
        uint64_t small = 0u, large = 0u, shared_small = 0u, shared_large = 0u;
        uint64_t warps = 0u, groups = 0u, gw = 0u, p1 = 0u, p2 = 0u, p3 = 0u, p4 = 0u;
        uint64_t pressure = 0u, group_large = 0u, tile = 0u, transient = 0u;
        uint64_t base = 0u, tail = 0u, t1 = 0u, t2 = 0u, minimum = 0u, rounded = 0u;

        if (flags != 0u || threads == 0u)
            return AGXW_G17_COMPUTE_EINVAL;

        if (checked_add_u64(primary_bytes, linked_bytes, &sum_p) != 0)
            return AGXW_G17_COMPUTE_EINVAL;
        if (min_primary_bytes > sum_p)
            sum_p = min_primary_bytes;
        if (checked_mul_u64(sum_p, 32u, &frame) != 0 ||
            checked_add_u64(frame, 0x4380u, &frame) != 0 ||
            checked_mul_u64(secondary_bytes, 32u, &secondary) != 0 ||
            checked_pages_u64(frame, 0x10000u, &primary_large) != 0 ||
            checked_pages_u64(secondary, 0x10000u, &secondary_large) != 0 ||
            checked_pages_u64(frame, 0x1000u, &p_small) != 0 ||
            checked_pages_u64(secondary, 0x1000u, &s_small) != 0 ||
            checked_add_u64(p_small, s_small, &small) != 0 ||
            checked_add_u64(primary_large, secondary_large, &large) != 0 ||
            checked_pages_u64(threadgroup_bytes, 0x1000u, &shared_small) != 0 ||
            checked_pages_u64(threadgroup_bytes, 0x10000u, &shared_large) != 0 ||
            checked_pages_u64(threads, 32u, &warps) != 0 || warps == 0u)
            return AGXW_G17_COMPUTE_EINVAL;

        groups = resident_warps / warps;
        if (threadgroup_bytes != 0u)
        {
            uint64_t sg_units = 0u, aligned_shared = 0u, sg_groups = 0u;
            if (checked_pages_u64(threadgroup_bytes, 64u, &sg_units) != 0 ||
                checked_mul_u64(sg_units, 64u, &aligned_shared) != 0 || aligned_shared == 0u)
                return AGXW_G17_COMPUTE_EINVAL;
            sg_groups = shared_budget / aligned_shared;
            if (sg_groups < groups)
                groups = sg_groups;
        }
        if (groups == 0u)
            return AGXW_G17_COMPUTE_EINVAL;

        if (checked_mul_u64(groups, warps, &gw) != 0)
            return AGXW_G17_COMPUTE_EINVAL;
        if (checked_mul_u64(gw < 96u ? gw : 96u, small, &p1) != 0 ||
            checked_mul_u64(gw < 10u ? gw : 10u, large, &p2) != 0 ||
            checked_mul_u64(groups, shared_small, &p3) != 0 ||
            checked_mul_u64(groups < 8u ? groups : 8u, shared_large, &p4) != 0 ||
            checked_add_u64(p1, p2, &p1) != 0 || checked_add_u64(p3, p4, &p3) != 0 ||
            checked_add_u64(p1, p3, &pressure) != 0)
            return AGXW_G17_COMPUTE_EINVAL;

        if (checked_mul_u64(warps < 10u ? warps : 10u, large, &group_large) != 0 ||
            checked_add_u64(shared_small, shared_large, &tile) != 0 ||
            checked_mul_u64(warps, small, &t1) != 0 ||
            checked_add_u64(t1, group_large, &t1) != 0 ||
            checked_add_u64(t1, tile, &t1) != 0)
            return AGXW_G17_COMPUTE_EINVAL;
        transient = (t1 > floor ? t1 - floor : 0u);
        if (checked_add_u64(transient, tile, &transient) != 0 ||
            checked_mul_u64(maximum, floor + 11u, &base) != 0 ||
            checked_add_u64(base, 58u, &base) != 0 ||
            checked_add_u64(large, shared_large, &tail) != 0 ||
            checked_add_u64(tail, 64u, &tail) != 0 ||
            checked_mul_u64(transient, maximum, &t1) != 0 ||
            checked_add_u64(shared_large, group_large, &t2) != 0 ||
            checked_mul_u64(t2, total, &t2) != 0 ||
            checked_add_u64(base, tail, &minimum) != 0 ||
            checked_add_u64(minimum, t1, &minimum) != 0 ||
            checked_add_u64(minimum, t2, &minimum) != 0 ||
            checked_mul_u64(minimum, clusters, &rounded) != 0 ||
            checked_add_u64(rounded, 7u, &rounded) != 0)
            return AGXW_G17_COMPUTE_EINVAL;
        rounded &= ~UINT64_C(7);
        if (rounded > (uint64_t)INT32_MAX || pressure > UINT32_MAX ||
            primary_large > 0xffu || secondary_large > 0xfu || shared_large > 3u)
            return AGXW_G17_COMPUTE_EINVAL;

        if ((uint32_t)primary_large > max_primary)
            max_primary = (uint32_t)primary_large;
        if ((uint32_t)secondary_large > max_secondary)
            max_secondary = (uint32_t)secondary_large;
        if ((uint32_t)shared_large > max_shared)
            max_shared = (uint32_t)shared_large;
        if ((uint32_t)rounded > max_min_pages)
            max_min_pages = (uint32_t)rounded;
        if ((uint32_t)pressure > max_pressure)
            max_pressure = (uint32_t)pressure;
    }

    {
        const uint64_t min_bytes = (uint64_t)max_min_pages << 12;
        uint32_t clamped_pressure = (uint32_t)(max_pressure / active_kicks);
        if (clamped_pressure < 96u)
            clamped_pressure = 96u;
        if (clamped_pressure > 512u)
            clamped_pressure = 512u;
        if (usc_capacity_bytes != 0u && min_bytes > usc_capacity_bytes)
            return AGXW_G17_COMPUTE_ENOTSUPP;
        out->valid = 1u;
        out->resource_flags = UINT64_C(0x14b) | ((uint64_t)max_primary << 10) |
                              ((uint64_t)max_secondary << 18) | ((uint64_t)max_shared << 22);
        out->pressure = clamped_pressure;
        out->minimum_bytes = min_bytes;
    }
    return 0;
}

int agxw_g17_compute_plan_resources(const uint8_t *payload, size_t bytes,
                                    uint64_t usc_capacity_bytes,
                                    struct agxw_g17_compute_resource_plan *out)
{
    return agxw_g17_compute_plan_resources_ex(payload, bytes, usc_capacity_bytes, 1u, 10u, out);
}

/* ---- command.rs / g18/uapi/command.rs ------------------------------------------------------- */

/* UapiComputeCommand::parse of e50ba38 g18/uapi/command.rs:476-514. */
int agxw_g17_parse_compute_command(const uint8_t *payload, size_t bytes,
                                   struct agxw_g17_compute_command *out)
{
    uint8_t raw[G18_COMPUTE_SIZE];
    size_t count, unused_tail;
    int has_resources;

    if (payload == NULL && bytes != 0u)
        return AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED;
    has_resources = bytes >= 4u && (get32(payload, 0) & AGXW_G17_COMPUTE_G18_RESOURCES) != 0u;
    if (has_resources && bytes < G18_COMPUTE_SIZE)
        return AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED;
    /* padded_payload::<UAPI_G18_COMPUTE_SIZE> */
    if (bytes > G18_COMPUTE_SIZE && !all_zero(payload + G18_COMPUTE_SIZE, bytes - G18_COMPUTE_SIZE))
        return AGXW_G17_TRANSLATE_PAYLOAD_TAIL;
    memset(raw, 0, sizeof(raw));
    count = bytes < G18_COMPUTE_SIZE ? bytes : G18_COMPUTE_SIZE;
    if (count != 0u)
        memcpy(raw, payload, count);
    unused_tail = has_resources ? G18_COMPUTE_SIZE : COMPUTE_SIZE;
    if (!all_zero(raw + TS_COPIES, SCS_LAYOUT - TS_COPIES) ||
        !all_zero(raw + UNSUPPORTED, COMPUTE_SIZE - UNSUPPORTED) ||
        !all_zero(raw + unused_tail, G18_COMPUTE_SIZE - unused_tail))
        return AGXW_G17_TRANSLATE_PAYLOAD_TAIL;

    memset(out, 0, sizeof(*out));
    if (has_resources)
        for (size_t i = 0; i < 16u; i++)
            out->g18_resources[i] = get32(raw, COMPUTE_SIZE + i * 4u);
    out->flags = get32(raw, 0x00);
    out->sampler_count = get32(raw, 0x04);
    out->control_stream_base = get64(raw, 0x08);
    out->control_stream_end = get64(raw, 0x10);
    out->sampler_heap = get64(raw, 0x18);
    out->helper.binary = get32(raw, 0x20);
    out->helper.config = get32(raw, 0x24);
    out->helper.data = get64(raw, 0x28);
    out->timestamps.start.handle = get32(raw, 0x30);
    out->timestamps.start.offset = get32(raw, 0x34);
    out->timestamps.end.handle = get32(raw, 0x38);
    out->timestamps.end.offset = get32(raw, 0x3c);
    out->scs_layout = get64(raw, SCS_LAYOUT);
    out->prior_vdm = get64(raw, PRIOR_VDM);
    out->prior_cdm = get64(raw, PRIOR_CDM);
    return 0;
}

/* command.rs require_range: covers() only for a nonempty, non-wrapping range. */
static int require_range(const struct agxw_g17_translate_space *space, uint64_t address,
                         uint64_t size, enum agxw_g17_gpu_access access)
{
    if (size > UINT64_MAX - address)
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    if (size == 0u || space->covers == NULL ||
        !space->covers(space->context, address, size, access))
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    return 0;
}

/* command.rs validate_sampler */
static int validate_sampler(const struct agxw_g17_translate_space *space, uint64_t heap,
                            uint32_t count)
{
    if (count > MAX_SAMPLERS)
        return AGXW_G17_TRANSLATE_SAMPLER_COUNT;
    if ((heap == 0u) != (count == 0u))
        return AGXW_G17_TRANSLATE_SAMPLER_PAIR;
    if (count != 0u)
    {
        if ((heap & (SAMPLER_SIZE - 1u)) != 0u)
            return AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT;
        return require_range(space, heap, (uint64_t)count * SAMPLER_SIZE, AGXW_G17_GPU_READ);
    }
    return 0;
}

static int helper_is_zero(const struct agxw_g17_uapi_helper *h)
{
    return h->binary == 0u && h->config == 0u && h->data == 0u;
}

static int g18_resources_zero(const uint32_t words[16])
{
    for (size_t i = 0; i < 16u; i++)
        if (words[i] != 0u)
            return 0;
    return 1;
}

/* command.rs:1114-1199 translate_compute_command. A caller-built list above 16
 * entries cannot come from the parser (Rust would panic slicing it): refused. */
int agxw_g17_translate_compute_command(const struct agxw_g17_compute_command *command,
                                       const struct agxw_g17_attachment_list *attachments,
                                       const struct agxw_g17_translate_space *space,
                                       struct agxw_g17_translated_compute *out)
{
    static const struct agxw_g17_attachment_list empty;
    const struct agxw_g17_attachment_list *list = attachments != NULL ? attachments : &empty;
    uint64_t add3[3] = {0, 0, 0};
    int e, has_add3 = 0;

    if ((e = agxw_g17_queue_usc_window_validate(space)) != 0)
        return e;
    if ((command->flags & ~(ADD3 | ADMITTED_FLAGS)) != 0u)
        return AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS;
    if (!g18_resources_zero(command->g18_resources))
        return AGXW_G17_TRANSLATE_FLAGS_UNSUPPORTED;
    if ((command->control_stream_base & 3u) != 0u || (command->control_stream_end & 3u) != 0u ||
        command->control_stream_end <= command->control_stream_base)
        return AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT;
    if ((e = require_range(space, command->control_stream_base,
                           command->control_stream_end - command->control_stream_base,
                           AGXW_G17_GPU_READ)) != 0)
        return e;
    if ((e = validate_sampler(space, command->sampler_heap, command->sampler_count)) != 0)
        return e;
    if (!helper_is_zero(&command->helper))
        return AGXW_G17_TRANSLATE_HELPER_PROGRAM;
    if (list->count > AGXW_G17_UAPI_MAX_ATTACHMENTS)
        return AGXW_G17_TRANSLATE_ATTACHMENT_COUNT;
    if ((command->flags & ADD3) != 0u)
    {
        if (list->count != 3u)
            return AGXW_G17_TRANSLATE_ADD3_PROOF_ATTACHMENTS;
        for (uint32_t i = 0; i < 3u; i++)
            if (list->entries[i].size < ADD3_BYTES)
                return AGXW_G17_TRANSLATE_ADD3_PROOF_ATTACHMENTS;
        if ((e = require_range(space, list->entries[0].address, ADD3_BYTES, AGXW_G17_GPU_READ)) != 0 ||
            (e = require_range(space, list->entries[1].address, ADD3_BYTES, AGXW_G17_GPU_READ)) != 0 ||
            (e = require_range(space, list->entries[2].address, ADD3_BYTES, AGXW_G17_GPU_WRITE)) != 0)
            return e;
        for (uint32_t i = 0; i < 3u; i++)
            add3[i] = list->entries[i].address;
        has_add3 = 1;
    }
    else
    {
        /* validate_attachments */
        for (uint32_t i = 0; i < list->count; i++)
            if ((e = require_range(space, list->entries[i].address, list->entries[i].size,
                                   AGXW_G17_GPU_WRITE)) != 0)
                return e;
    }

    memset(out, 0, sizeof(*out));
    out->usc_exec_base = space->usc_base;
    out->control_stream_base = command->control_stream_base;
    out->control_stream_end = command->control_stream_end;
    out->control_stream_terminator = command->control_stream_end - 4u;
    out->sampler_heap = command->sampler_heap;
    out->sampler_count = command->sampler_count;
    out->attachments = *list;
    out->has_add3_buffers = (uint8_t)has_add3;
    memcpy(out->add3_buffers, add3, sizeof(add3));
    out->timestamps = command->timestamps;
    out->scs_layout = command->scs_layout;
    out->matrix_ops = (command->flags & AGXW_G17_COMPUTE_USES_MATRIX) != 0u ? 1u : 0u;
    return 0;
}

/* drm.rs:273-298 */
int agxw_g17_admit_compute(const struct agxw_g17_compute_command *command)
{
    const struct agxw_g17_uapi_stamps *t = &command->timestamps;
    uint64_t stream_bytes;

    if ((command->flags & ~ADMITTED_FLAGS) != 0u || command->sampler_heap != 0u ||
        command->sampler_count != 0u || t->start.handle != 0u || t->start.offset != 0u ||
        t->end.handle != 0u || t->end.offset != 0u)
        return AGXW_G17_COMPUTE_PROFILE_REFUSED;
    /* saturating_sub */
    stream_bytes = command->control_stream_end > command->control_stream_base
                       ? command->control_stream_end - command->control_stream_base
                       : 0u;
    if (stream_bytes > AGXW_G17_M5_COMPUTE_STREAM_BYTES)
        return AGXW_G17_COMPUTE_STREAM_REFUSED;
    return 0;
}

int agxw_g17_translate_compute(const uint8_t *payload, size_t bytes,
                               const struct agxw_g17_attachment_list *attachments,
                               const struct agxw_g17_translate_space *space,
                               struct agxw_g17_translated_compute *out)
{
    struct agxw_g17_compute_command command;
    int e;

    if ((e = agxw_g17_parse_compute_command(payload, bytes, &command)) != 0)
        return e;
    if (command.prior_vdm != 0u || command.prior_cdm != 0u)
        return AGXW_G17_TRANSLATE_PRIOR_REFUSED;
    if ((e = agxw_g17_admit_compute(&command)) != 0)
        return e;
    return agxw_g17_translate_compute_command(&command, attachments, space, out);
}

/* ---- compute.rs ---------------------------------------------------------------------------- */

static int add(uint64_t base, uint64_t offset, uint64_t *out)
{
    if (offset > UINT64_MAX - base)
        return AGXW_G17_COMPUTE_ADDRESS_OVERFLOW;
    *out = base + offset;
    return 0;
}

int agxw_g17_build_compute_registers(const struct agxw_g17_compute_parameters *p,
                                     struct agxw_g17_compute_register out[AGXW_G17_COMPUTE_REGISTER_COUNT])
{
    /* 25G76 / 26B123 / M5_GRAPH generateRegisterList; the final 0xa599 write restores 0x60. */
    const uint64_t context = ((uint64_t)p->context_id << 8) | (uint64_t)p->work_ordinal;
    const uint64_t control_538 = p->descriptor_control_538 == 0u ? 0x60u : p->descriptor_control_538;
    const uint64_t preempt_off =
        (p->m5_graph != 0u && p->num_clusters <= 4u) ? UINT64_C(0x1b80) : UINT64_C(0x1480);
    const uint64_t base_mode =
        (p->g17p_regs != 0u || (p->m5_graph != 0u && p->num_clusters > 4u))
            ? UINT64_C(0x10c08860)
            : ((p->descriptor_flag_60a ? UINT64_C(0x14c08a60) : UINT64_C(0x10c08860)) |
               (p->descriptor_flag_60b ? UINT64_C(0x80) : 0u));
    const uint64_t mode = base_mode | (p->num_clusters > 4u ? UINT64_C(0x9c) : 0u);
    uint64_t bank = 0u, tail = 0u;
    uint64_t v[10];
    int e;

    compute_operand_layout(p->num_clusters, p->cores_per_cluster, &bank, &tail, NULL);
    if ((e = add(p->preempt_base, preempt_off + 0u, &v[0])) != 0 ||
        (e = add(p->preempt_base, preempt_off + 8u, &v[1])) != 0 ||
        (e = add(p->preempt_base, preempt_off + 16u, &v[2])) != 0 ||
        (e = add(p->preempt_base, preempt_off + 24u, &v[3])) != 0 ||
        (e = add(p->operand_state_base, bank * 2u + 0x800u, &v[4])) != 0 ||
        (e = add(p->operand_state_base, tail, &v[5])) != 0 ||
        (e = add(p->operand_state_base, bank + 0x405u, &v[6])) != 0 ||
        (e = add(p->operand_state_base, bank * 2u + 0x400u, &v[7])) != 0 ||
        (e = add(p->operand_state_base, 0x00005u, &v[8])) != 0 ||
        (e = add(p->operand_state_base, bank, &v[9])) != 0)
        return e;
    {
        const struct agxw_g17_compute_register r[AGXW_G17_COMPUTE_REGISTER_COUNT] = {
            {0x1a510u, p->preempt_base},
            {0x1a420u, p->cdm_base},
            {0x1a4d0u, v[0]},
            {0x1a4d8u, v[1]},
            {0x1a4e0u, v[2]},
            {0x1a4e8u, v[3]},
            {0x1a440u, UINT64_C(0x0000000154024201)},
            {0x0d4a1u, p->descriptor_control_530},
            {0x0d411u, UINT64_C(0x0000000200000001)},
            {0x0a599u, (control_538 << 32) | UINT64_C(0x00400020)},
            {0x1a458u, mode},
            {0x101d9u, 0x1cu},
            {0x1a089u, 0u},
            {0x1a091u, 0u},
            {0x1a059u, 0u},
            {0x1a061u, 0u},
            {0x1a0b9u, 0u},
            {0x1a0c1u, 0u},
            {0x101d1u, 0u},
            {0x0d479u, 0u},
            {0x1a0e9u, 8u},
            {0x1a141u, 0u},
            {0x107a1u, UINT64_C(0xff0000) | (p->matrix_ops ? (UINT64_C(1) << 25) : 0u)},
            {0x1a540u, p->dispatch_identity},
            {0x014a9u, p->dispatch_identity},
            {0x0a351u, p->dispatch_identity},
            {0x0a731u, 0u},
            {0x10201u, context},
            {0x10428u, context},
            {0x14028u, p->private_pool_hw_id},
            {0x14070u, p->robustness | 1u},
            {0x10229u, v[4]},
            {0x140a8u, v[5]},
            {0x10099u, v[6]},
            {0x10091u, v[7]},
            {0x0a5c1u, v[8]},
            {0x0a5c9u, v[9]},
            {0x0a731u, 0u},
            {0x1a440u, UINT64_C(0x0000000154024209)},
            {0x0a599u, UINT64_C(0x0000006000400020)},
        };
        memcpy(out, r, sizeof(r));
    }
    return 0;
}

static void put_register(uint8_t *p, size_t o, const struct agxw_g17_compute_register *r)
{
    put32(p, o, r->number);
    put64(p, o + 4u, r->value);
}

int agxw_g17_encode_compute_registers(const struct agxw_g17_compute_parameters *p, uint8_t *bytes,
                                      size_t len)
{
    struct agxw_g17_compute_register r[AGXW_G17_COMPUTE_REGISTER_COUNT];
    int e;

    if (bytes == NULL || len < AGXW_G17_COMPUTE_REGISTER_BYTES)
        return AGXW_G17_COMPUTE_BUFFER_TOO_SMALL;
    if ((e = agxw_g17_build_compute_registers(p, r)) != 0)
        return e;
    for (size_t i = 0; i < AGXW_G17_COMPUTE_REGISTER_COUNT; i++)
        put_register(bytes, i * 12u, &r[i]);
    return 0;
}

int agxw_g17_encode_compute_descriptor(const struct agxw_g17_compute_descriptor *p, uint8_t *raw,
                                       size_t len)
{
    static const uint16_t base_counts[4] = {37u, 39u, 39u, 40u};
    static const uint16_t g17p_counts[4] = {34u, 35u, 35u, 36u};
    static const uint32_t secondary_numbers[4] = {0x10099u, 0x10091u, 0x0a5c1u, 0x0a5c9u};
    struct agxw_g17_compute_register r[AGXW_G17_COMPUTE_REGISTER_COUNT];
    struct agxw_g17_compute_register prog[AGXW_G17_COMPUTE_REGISTER_MAX_COUNT];
    uint16_t counts[4];
    uint64_t bank = 0u, primary_alias, secondary_alias, secondary[4], secondary_offsets[4];
    const size_t tail_off = p->registers.m5_graph != 0u ? 0xfacu : 0xfb2u;
    size_t reg_count = 0u;
    int e;

    if (raw == NULL || len < AGXW_G17_COMPUTE_DESCRIPTOR_BYTES)
        return AGXW_G17_COMPUTE_BUFFER_TOO_SMALL;
    if (p->cdm_terminator < p->registers.cdm_base)
        return AGXW_G17_COMPUTE_CDM_TERMINATOR_BEFORE_STREAM;
    if ((e = agxw_g17_build_compute_registers(&p->registers, r)) != 0 ||
        (e = add(p->descriptor_low_alias, 0x40u, &primary_alias)) != 0 ||
        (e = add(p->descriptor_low_alias, 0x760u, &secondary_alias)) != 0)
        return e;
    compute_operand_layout(p->registers.num_clusters, p->registers.cores_per_cluster,
                           &bank, NULL, NULL);
    secondary_offsets[0] = 5u;
    secondary_offsets[1] = bank;
    secondary_offsets[2] = bank + 0x405u;
    secondary_offsets[3] = bank * 2u + 0x400u;
    for (size_t i = 0; i < 4u; i++)
        if ((e = add(p->registers.operand_state_base, secondary_offsets[i], &secondary[i])) != 0)
            return e;

    if (p->registers.g17p_regs != 0u)
    {
        /* Linux g17/fw/m5/compute.rs:685-725: 36-register G17P silicon compute program
         * (omits M5-only 0x0d4a1, 0x1a141, and both 0x0a731; places 0x0a599 + 0x0d411
         * immediately after 0x107a1). */
        struct agxw_g17_compute_register r_a599 = r[9];
        struct agxw_g17_compute_register r_d411 = r[8];
        for (size_t i = 0; i < AGXW_G17_COMPUTE_REGISTER_COUNT; i++)
        {
            if (r[i].number == 0x0d4a1u || r[i].number == 0x1a141u || r[i].number == 0x0a731u ||
                i == 8u || i == 9u)
                continue;
            prog[reg_count++] = r[i];
            if (r[i].number == 0x107a1u)
            {
                prog[reg_count - 1u].value &= ~(UINT64_C(1) << 25);
                prog[reg_count++] = r_a599;
                prog[reg_count++] = r_d411;
            }
        }
        memcpy(counts, g17p_counts, sizeof(counts));
    }
    else if (p->registers.matrix_ops)
    {
        prog[reg_count++] = (struct agxw_g17_compute_register){0x17f1u, 1u};
        for (size_t i = 0; i < AGXW_G17_COMPUTE_REGISTER_COUNT; i++)
        {
            if (i == 33u)
                prog[reg_count++] = (struct agxw_g17_compute_register){0x17e9u, 1u};
            prog[reg_count++] = r[i];
        }
        for (size_t i = 0; i < 4u; i++)
            counts[i] = (uint16_t)(base_counts[i] + 2u);
    }
    else
    {
        memcpy(prog, r, sizeof(r));
        reg_count = AGXW_G17_COMPUTE_REGISTER_COUNT;
        memcpy(counts, base_counts, sizeof(counts));
    }

    memset(raw, 0, AGXW_G17_COMPUTE_DESCRIPTOR_BYTES);
    put32(raw, 0x00, 3u);
    put32(raw, 0x0c, (uint32_t)p->registers.context_id);
    put32(raw, 0x748, ((uint32_t)(reg_count * 12u) << 16) | (uint32_t)reg_count);
    put32(raw, 0xe68, 0x00300004u);
    put32(raw, 0xf20, (uint32_t)(p->registers.dispatch_identity >> 32));
    put32(raw, 0xf28, UINT32_MAX);
    put32(raw, 0xf50, p->event_machine_stamp);
    put32(raw, 0xf54, p->queue_id);
    put32(raw, 0xf58, p->queue_ordinal);
    put32(raw, 0xf5c, p->has_event ? 1u : 0u);
    put32(raw, 0xf60, p->submission_index);
    put32(raw, 0xf70, p->descriptor_work_ordinal);
    put64(raw, 4, p->submit_sequence);
    put64(raw, 0x10, p->scheduler_record);
    put64(raw, 0x740, primary_alias);
    put64(raw, 0xe60, secondary_alias);
    put64(raw, 0xed8, p->registers.preempt_base);
    put64(raw, 0xee0, p->cdm_terminator);
    put64(raw, 0xf08, UINT64_C(0x0000000154024201));
    put64(raw, 0xf40, p->dispatch_stamps[0]);
    put64(raw, 0xf48, p->dispatch_stamps[1]);
    put64(raw, 0xf68, p->registers.dispatch_identity & UINT64_C(0xffffffff));
    put64(raw, 0xf7c, p->status[0]);
    put64(raw, 0xf84, p->status[1]);
    put64(raw, 0xf8c, p->timestamps[0]);
    put64(raw, 0xf94, p->timestamps[1]);
    put64(raw, tail_off + 0x00u, p->shared_control);
    put64(raw, tail_off + 0x19u, p->zero_page);
    for (size_t i = 0; i < 4u; i++)
        put16(raw, 0x18u + i * 2u, counts[i]);
    for (size_t i = 0; i < reg_count; i++)
        put_register(raw, 0x40u + i * 12u, &prog[i]);
    for (size_t i = 0; i < 4u; i++)
    {
        const struct agxw_g17_compute_register s = {secondary_numbers[i], secondary[i]};
        put_register(raw, 0x760u + i * 12u, &s);
    }
    raw[tail_off + 0x08u] = p->shared_control_enabled ? 1u : 0u;
    memcpy(raw + tail_off + 0x09u, p->event_metadata, 16u);
    raw[tail_off + 0x21u] = p->owner_id;
    return 0;
}

/* ---- application_compute.rs ---------------------------------------------------------------- */

int agxw_g17_compute_generation_admitted(uint32_t generation)
{
    return generation >= 1u && generation <= AGXW_G17_MAX_GRAPHICS_GENERATION;
}

uint32_t agxw_g17_compute_pointer_head(uint32_t generation)
{
    return agxw_g17_graphics_pointer_head(generation);
}

uint64_t agxw_g17_compute_queue_address(void)
{
    return GRAPH + (uint64_t)QUEUE_ID * 0xc0u;
}

uint64_t agxw_g17_compute_slot_desc_va(uint32_t slot)
{
    slot &= (AGXW_G17_COMPUTE_MAX_INFLIGHT - 1u);
    return slot == 0u ? DESC : DESC_RING + (uint64_t)(slot - 1u) * DESC_SLOT_BYTES;
}

uint64_t agxw_g17_compute_slot_desc_low_va(uint32_t slot)
{
    slot &= (AGXW_G17_COMPUTE_MAX_INFLIGHT - 1u);
    return slot == 0u ? DESC_LOW : DESC_RING_LOW + (uint64_t)(slot - 1u) * DESC_SLOT_BYTES;
}

static uint8_t *slot_desc_cpu(uint8_t *descriptor, uint8_t *desc_ring, uint32_t slot)
{
    if (slot == 0u)
        return descriptor;
    if (desc_ring == NULL || slot >= AGXW_G17_COMPUTE_MAX_INFLIGHT)
        return NULL;
    return desc_ring + (size_t)(slot - 1u) * DESC_SLOT_BYTES;
}

size_t agxw_g17_compute_slot_sched_offset(uint32_t slot)
{
    slot &= (AGXW_G17_COMPUTE_MAX_INFLIGHT - 1u);
    return (size_t)(SCHEDULER - DESC) + (size_t)slot * COMPUTE_SCHED_STRIDE;
}

size_t agxw_g17_compute_slot_signals_offset(uint32_t slot)
{
    slot &= (AGXW_G17_COMPUTE_MAX_INFLIGHT - 1u);
    return (size_t)slot * COMPUTE_SIGNALS_STRIDE;
}

size_t agxw_g17_compute_slot_kick_offset(uint32_t slot)
{
    slot &= (AGXW_G17_COMPUTE_MAX_INFLIGHT - 1u);
    return (size_t)(CONFIG + 0x200u) + (size_t)slot * COMPUTE_KICK_STRIDE;
}

static int compute_encode_descriptor_slot_impl(uint8_t *descriptor, uint8_t *desc_ring,
                                               uint8_t *signals, uint8_t *desc_staging,
                                               const struct agxw_g17_compute_owner *owner,
                                               const struct agxw_g17_translated_compute *command,
                                               uint32_t generation, uint32_t slot)
{
    struct agxw_g17_compute_descriptor d;
    uint8_t *desc_dst = slot_desc_cpu(descriptor, desc_ring, slot);
    const size_t sched_off = agxw_g17_compute_slot_sched_offset(slot);
    const size_t sig_off = agxw_g17_compute_slot_signals_offset(slot);
    uint8_t *target = desc_staging != NULL ? desc_staging : desc_dst;
    const uint64_t op_size =
        agxw_g17_compute_operand_bytes(owner->num_clusters, owner->cores_per_cluster);
    int e;

    if (!agxw_g17_compute_generation_admitted(generation) ||
        slot >= AGXW_G17_COMPUTE_MAX_INFLIGHT || desc_dst == NULL)
        return AGXW_G17_COMPUTE_EINVAL;
    /* storage + op_size / + op_size + 0x4000 are unchecked adds in Rust (a kernel
     * build with overflow checks panics): refuse before writing. */
    if (owner->storage > UINT64_MAX - (op_size + UINT64_C(0x4000)))
        return AGXW_G17_COMPUTE_EINVAL;
    memset(descriptor + sched_off, 0, 0xc8u);
    put64(descriptor, sched_off, SIGNALS);
    put32(descriptor, sched_off + 0x10u, 0x50u);
    if (signals != NULL)
    {
        put64(signals, sig_off + 0xc0u, 0u);
        put64(signals, sig_off + 0xc8u, 0u);
        put64(signals, sig_off + COMPUTE_TIMESTAMPS_OFF, 0u);
        put64(signals, sig_off + COMPUTE_TIMESTAMPS_OFF + 8u, 0u);
    }

    memset(&d, 0, sizeof(d));
    d.registers.preempt_base = owner->storage + op_size;
    d.registers.cdm_base = command->control_stream_base;
    d.registers.dispatch_identity = UINT64_C(0x0000000100000001);
    d.registers.context_id = owner->context_id;
    d.registers.work_ordinal = 0u;
    d.registers.robustness = owner->storage + op_size + UINT64_C(0x4000);
    d.registers.operand_state_base = owner->storage;
    d.registers.private_pool_hw_id = AGXW_G17_COMPUTE_USC_HARDWARE_ID;
    d.registers.descriptor_control_530 =
        command->resource_plan.valid ? command->resource_plan.resource_flags : UINT64_C(0x54b);
    d.registers.descriptor_control_538 =
        command->resource_plan.valid ? (uint64_t)command->resource_plan.pressure : UINT64_C(0xf5);
    d.registers.descriptor_flag_60a = 0u;
    d.registers.descriptor_flag_60b = 0u;
    d.registers.matrix_ops = owner->g17p_regs != 0u ? 0u : command->matrix_ops;
    d.registers.g17p_regs = owner->g17p_regs;
    d.registers.m5_graph = owner->m5_graph;
    d.registers.num_clusters = owner->num_clusters;
    d.registers.cores_per_cluster = owner->cores_per_cluster;
    d.submit_sequence = 0u;
    d.scheduler_record = DESC + (uint64_t)sched_off;
    d.descriptor_low_alias = agxw_g17_compute_slot_desc_low_va(slot);
    d.cdm_terminator = command->control_stream_terminator;
    d.dispatch_stamps[0] = SIGNALS + (uint64_t)sig_off + 0x40u;
    d.dispatch_stamps[1] = SIGNALS + (uint64_t)sig_off + 0x80u;
    d.event_machine_stamp = generation * 0x100u;
    d.queue_id = QUEUE_ID;
    d.queue_ordinal = 0u;
    d.has_event = 0u;
    d.submission_index = generation;
    d.status[0] = SIGNALS + (uint64_t)sig_off + 0xc0u;
    d.status[1] = SIGNALS + (uint64_t)sig_off + 0xc8u;
    if (signals != NULL)
    {
        d.timestamps[0] = SIGNALS + (uint64_t)sig_off + COMPUTE_TIMESTAMPS_OFF;
        d.timestamps[1] = SIGNALS + (uint64_t)sig_off + COMPUTE_TIMESTAMPS_OFF + 8u;
    }
    else
    {
        d.timestamps[0] = 0u;
        d.timestamps[1] = 0u;
    }
    d.shared_control = owner->usc_control;
    d.shared_control_enabled = 1u;
    d.zero_page = ZERO;
    d.owner_id = 1u;
    d.descriptor_work_ordinal = 0u;
    e = agxw_g17_encode_compute_descriptor(&d, target, AGXW_G17_COMPUTE_DESCRIPTOR_BYTES);
    if (e != 0)
        return AGXW_G17_COMPUTE_EINVAL;
    if (desc_staging != NULL)
        memcpy(desc_dst, desc_staging, AGXW_G17_COMPUTE_DESCRIPTOR_BYTES);
    return 0;
}

int agxw_g17_compute_encode_descriptor_object(uint8_t *descriptor,
                                              const struct agxw_g17_compute_owner *owner,
                                              const struct agxw_g17_translated_compute *command,
                                              uint32_t generation)
{
    return compute_encode_descriptor_slot_impl(descriptor, NULL, NULL, NULL, owner, command,
                                               generation, 0u);
}

int agxw_g17_compute_prepare_entry_slot_wait(uint32_t generation, uint32_t slot, uint8_t matrix_ops,
                                             uint8_t g17p_regs, uint32_t wait_frag_gen,
                                             struct agxw_g17_sksm_prepared *out)
{
    struct agxw_g17_sksm_queue queue;
    struct agxw_g17_sksm_dependency barrier_dep;
    struct agxw_g17_sksm_operands o;
    const uint64_t desc_va = agxw_g17_compute_slot_desc_va(slot);
    const uint64_t desc_low_va = agxw_g17_compute_slot_desc_low_va(slot);

    if (!agxw_g17_compute_generation_admitted(generation) || slot >= AGXW_G17_COMPUTE_MAX_INFLIGHT)
        return AGXW_G17_COMPUTE_EINVAL;
    memset(&queue, 0, sizeof(queue));
    queue.id = (uint8_t)QUEUE_ID;
    queue.priority = 2u;
    queue.current_stamp = generation;
    queue.submitted = 0u;
    queue.has_previous_stamp = generation != 1u;
    queue.previous_stamp = generation != 1u ? (uint64_t)generation - 1u : 0u;
    memset(&o, 0, sizeof(o));
    memset(&barrier_dep, 0, sizeof(barrier_dep));
    if (wait_frag_gen != 0u)
    {
        barrier_dep.queue_id = 11u; /* AGXW_G17 graphics fragment queue */
        barrier_dep.stamp = wait_frag_gen;
        barrier_dep.kind = 1u;
        o.barriers = &barrier_dep;
        o.barrier_count = 1u;
    }
    else
    {
        o.barriers = NULL;
        o.barrier_count = 0u;
    }
    o.first_predecessor = 0u;
    o.implicit_dependency_type = 1u;
    o.has_mcache = 0u;
    o.flag_bit63 = (!g17p_regs && matrix_ops != 0u) ? 1u : 0u;
    o.payload[0] = desc_va;
    o.payload[1] = agxw_g17_compute_queue_address();
    o.qos_byte_32 = 3u;
    o.qos_class_40 = 8u;
    o.qos_word_48 = 0xffffu;
    o.rce_kind = 0u;
    o.rce[0].address = desc_low_va + 0x40u;
    o.rce[0].tag = g17p_regs != 0u ? 34u : (matrix_ops != 0u ? 39u : 37u);
    o.rce[1].address = desc_low_va + 0x760u;
    o.rce[1].tag = 4u;
    o.auxiliary = UINT64_C(0x3fffffffffffff);
    return agxw_g17_prepare_sksm_entry(&queue, &o, out) != 0 ? AGXW_G17_COMPUTE_EINVAL : 0;
}

int agxw_g17_compute_prepare_entry_slot_ex(uint32_t generation, uint32_t slot, uint8_t matrix_ops,
                                           uint8_t g17p_regs,
                                           struct agxw_g17_sksm_prepared *out)
{
    return agxw_g17_compute_prepare_entry_slot_wait(generation, slot, matrix_ops, g17p_regs, 0u,
                                                    out);
}

int agxw_g17_compute_prepare_entry_slot(uint32_t generation, uint32_t slot, uint8_t matrix_ops,
                                        struct agxw_g17_sksm_prepared *out)
{
    return agxw_g17_compute_prepare_entry_slot_ex(generation, slot, matrix_ops, 0u, out);
}

int agxw_g17_compute_prepare_entry(uint32_t generation, struct agxw_g17_sksm_prepared *out)
{
    return agxw_g17_compute_prepare_entry_slot(generation, 0u, 0u, out);
}

int agxw_g17_compute_prepare_kick(uint32_t generation, uint8_t out[AGXW_G17_SKSM_ADD_KICKS_BYTES])
{
    if (!agxw_g17_compute_generation_admitted(generation))
        return AGXW_G17_COMPUTE_EINVAL;
    return agxw_g17_encode_sksm_add_kicks((uint8_t)QUEUE_ID, 2u, generation, 1u, out) != 0
               ? AGXW_G17_COMPUTE_EINVAL
               : 0;
}

int agxw_g17_compute_install_check(const struct agxw_g17_translated_compute *command,
                                   const struct agxw_g17_compute_registration *registration)
{
    /* Helpers, timestamps, legacy sampler registers and the add3 proof are
     * excluded before anything is allocated or published. */
    if (command->sampler_heap != 0u || command->sampler_count != 0u || command->has_add3_buffers)
        return AGXW_G17_COMPUTE_ENOTSUPP;
    for (size_t i = 0; i < 5u; i++)
        if (registration->slot[i] != 0u)
            return AGXW_G17_COMPUTE_EBUSY;
    if (registration->scheduler != 0u)
        return AGXW_G17_COMPUTE_EBUSY;
    return 0;
}

/* The `configuration` closure of M5ApplicationCompute::new. */
static int channel_config(const struct agxw_g17_compute_owner *owner, int install,
                          uint8_t out[AGXW_G17_CHANNEL_CONFIG_BYTES])
{
    struct agxw_g17_channel_config c;

    memset(&c, 0, sizeof(c));
    c.ring_low = ENTRY_LOW;
    c.ring_high = ENTRY;
    c.queue_id = (uint8_t)QUEUE_ID;
    c.priority = 2u;
    c.install_queue = (uint8_t)(install != 0);
    c.gpu_context = owner->context_id;
    c.has_event = (uint8_t)(install == 0);
    if (!install)
    {
        c.event.address = owner->usc_control;
        c.event.timestamp = 1u;
        c.event.index = AGXW_G17_COMPUTE_USC_HARDWARE_ID;
    }
    c.channel_control = GRAPH + CONTROL;
    c.update_scheduler = (uint8_t)(install != 0);
    c.scheduler_index = 0u;
    c.channel_stamp_index = 0u;
    c.update_context = (uint8_t)(install == 0);
    c.owner_context = install ? 0u : 1u;
    c.extended_command = 0u;
    return agxw_g17_encode_channel_config(&c, out) != 0 ? AGXW_G17_COMPUTE_EINVAL : 0;
}

int agxw_g17_compute_install_encode(const struct agxw_g17_compute_objects *objects,
                                    const struct agxw_g17_compute_owner *owner,
                                    const struct agxw_g17_translated_compute *command)
{
    struct agxw_g17_sksm_prepared prepared;
    struct agxw_g17_channel_state_reset_values reset_values;
    uint8_t install[AGXW_G17_CHANNEL_CONFIG_BYTES], config[AGXW_G17_CHANNEL_CONFIG_BYTES];
    uint8_t kick[AGXW_G17_SKSM_ADD_KICKS_BYTES];
    uint8_t *graph = objects->graph;
    const size_t queue = (size_t)QUEUE_ID * 0xc0u;
    int e;

    /* The submitted count is the host's; firmware republishes the completed
     * count into the scheduler record each generation. */
    put32(objects->signals, 0, 1u);
    if ((e = compute_encode_descriptor_slot_impl(objects->descriptor, objects->desc_ring,
                                                 objects->signals, NULL, owner, command, 1u,
                                                 0u)) != 0)
        return e;
    put64(objects->list, 8, LIST);
    if ((e = agxw_g17_compute_prepare_entry_slot_ex(1u, 0u, command->matrix_ops,
                                                    owner->g17p_regs != 0u ? 1u : 0u,
                                                    &prepared)) != 0)
        return e;
    memcpy(objects->entry + prepared.offset, prepared.bytes, sizeof(prepared.bytes));
    if ((e = channel_config(owner, 1, install)) != 0 || (e = channel_config(owner, 0, config)) != 0 ||
        (e = agxw_g17_compute_prepare_kick(1u, kick)) != 0)
        return e;

    memset(&reset_values, 0, sizeof(reset_values));
    reset_values.uncached_state = GRAPH + POINTERS;
    reset_values.command_pointer_ring = GRAPH + ITEMS;
    reset_values.gpu_va_10 = LIST;
    reset_values.word_48 = 0u;
    reset_values.gpu_va_9c = GRAPH + CONTROL;
    agxw_g17_encode_channel_state_reset(&reset_values, graph + queue);
    put32(graph, queue + 0x28u, 2u);
    put32(graph, queue + 0x2cu, 2u);
    put32(graph, queue + 0x40u, 2u);
    graph[queue + 0x36u] = 0xffu;
    graph[queue + 0x37u] = 0xffu;
    put32(graph, POINTERS + 0x50u, UINT32_MAX);
    put32(graph, POINTERS + 0x60u, 0x500u);
    graph[CONTROL] = 0xffu;
    graph[CONTROL + 1u] = 0xffu;
    graph[CONTROL + 5u] = 1u;
    graph[CONTROL + 0x26u] = 2u;
    graph[CONTROL + 0x33u] = 0xffu;
    memcpy(graph + CONFIG, install, sizeof(install));
    memcpy(graph + CONFIG + 0x100u, config, sizeof(config));
    memcpy(graph + CONFIG + 0x200u, kick, sizeof(kick));
    put64(graph, ITEMS + 0u, GRAPH + CONFIG);
    put64(graph, ITEMS + 8u, DESC);
    put64(graph, ITEMS + 16u, GRAPH + CONFIG + 0x100u);
    put64(graph, ITEMS + 24u, GRAPH + CONFIG + 0x200u);
    put32(graph, POINTERS + 0x40u, 1u);
    return 0;
}

void agxw_g17_compute_counters(const uint8_t *graph, uint32_t out[3])
{
    out[0] = get32(graph, POINTERS);
    out[1] = get32(graph, POINTERS + 0x30u);
    out[2] = get32(graph, POINTERS + 0x40u);
}

void agxw_g17_compute_recovery_target(uint8_t *graph)
{
    put32(graph, POINTERS + AGXW_G17_POINTER_RECOVERY_TARGET, get32(graph, POINTERS + 0x40u));
}

void agxw_g17_compute_recovery_rearm(uint8_t *graph)
{
    put32(graph, CONFIG + 0x100u + AGXW_G17_CHANNEL_UPDATE_SCHEDULER, 1u);
}

int agxw_g17_compute_installed(const uint8_t *graph,
                               const struct agxw_g17_compute_registration *registration)
{
    const uint64_t *slot = registration->slot;
    const uint32_t header = get32(graph, CONTROL);
    const uint64_t bitmap = get64(graph, CONTROL + 0x12u);

    return (slot[0] & 1u) != 0u && slot[1] == ENTRY && slot[2] == ENTRY_LOW &&
           slot[3] == (UINT64_C(4) << 32) && (uint32_t)slot[4] == 2u &&
           registration->scheduler == GRAPH + CONTROL && (header & 0xffu) != 0xffu &&
           ((header >> 8) & 0xffu) != 0xffu && ((header >> 16) & 0xffu) == 4u &&
           bitmap == (UINT64_C(1) << QUEUE_ID);
}

static int counters_at(const uint8_t *graph, uint32_t head)
{
    uint32_t c[3];
    agxw_g17_compute_counters(graph, c);
    return c[0] == head && c[1] == head && c[2] == head;
}

int agxw_g17_compute_stage_slot_wait(const struct agxw_g17_compute_objects *objects,
                                     const struct agxw_g17_compute_owner *owner,
                                     const struct agxw_g17_translated_compute *command,
                                     uint32_t generation, uint32_t slot, int pipelined,
                                     uint32_t wait_frag_gen,
                                     const struct agxw_g17_compute_registration *registration,
                                     uint8_t *desc_staging)
{
    const uint64_t desc_va = agxw_g17_compute_slot_desc_va(slot);
    const size_t kick_off = agxw_g17_compute_slot_kick_offset(slot);
    const uint64_t addresses[3] = {desc_va, GRAPH + CONFIG + 0x100u, GRAPH + (uint64_t)kick_off};
    struct agxw_g17_sksm_prepared prepared;
    uint8_t kick[AGXW_G17_SKSM_ADD_KICKS_BYTES];
    int e;

    if (generation < 2u || !agxw_g17_compute_generation_admitted(generation) ||
        slot >= AGXW_G17_COMPUTE_MAX_INFLIGHT)
        return AGXW_G17_COMPUTE_EINVAL;
    if ((!pipelined &&
         !counters_at(objects->graph, agxw_g17_compute_pointer_head(generation - 1u))) ||
        !agxw_g17_compute_installed(objects->graph, registration))
        return AGXW_G17_COMPUTE_EBUSY;
    if ((e = compute_encode_descriptor_slot_impl(objects->descriptor, objects->desc_ring,
                                                 objects->signals, desc_staging, owner, command,
                                                 generation, slot)) != 0)
        return e;
    if ((e = agxw_g17_compute_prepare_entry_slot_wait(generation, slot, command->matrix_ops,
                                                      owner->g17p_regs != 0u ? 1u : 0u,
                                                      wait_frag_gen, &prepared)) != 0)
        return e;
    /* Every preceding user of this 256-entry SKSM slot has retired (inflight <= 8).
     * Preserve the first-use check. */
    if (generation < 256u && !all_zero(objects->entry + prepared.offset, sizeof(prepared.bytes)))
        return AGXW_G17_COMPUTE_EBUSY;
    memcpy(objects->entry + prepared.offset, prepared.bytes, sizeof(prepared.bytes));
    if ((e = agxw_g17_compute_prepare_kick(generation, kick)) != 0)
        return e;
    memset(objects->graph + kick_off, 0, COMPUTE_KICK_STRIDE);
    memcpy(objects->graph + kick_off, kick, sizeof(kick));
    for (uint32_t i = 0; i < 3u; i++)
    {
        const uint64_t absolute = 1u + ((uint64_t)generation - 1u) * 3u + i;
        const size_t offset = ITEMS + (size_t)(absolute % POINTER_COUNT) * 8u;
        if (absolute < POINTER_COUNT && !all_zero(objects->graph + offset, 8u))
            return AGXW_G17_COMPUTE_EBUSY;
        put64(objects->graph, offset, addresses[i]);
    }
    return 0;
}

int agxw_g17_compute_stage_slot(const struct agxw_g17_compute_objects *objects,
                                const struct agxw_g17_compute_owner *owner,
                                const struct agxw_g17_translated_compute *command,
                                uint32_t generation, uint32_t slot, int pipelined,
                                const struct agxw_g17_compute_registration *registration,
                                uint8_t *desc_staging)
{
    return agxw_g17_compute_stage_slot_wait(objects, owner, command, generation, slot, pipelined,
                                            0u, registration, desc_staging);
}

int agxw_g17_compute_stage_next_staged(const struct agxw_g17_compute_objects *objects,
                                       const struct agxw_g17_compute_owner *owner,
                                       const struct agxw_g17_translated_compute *command,
                                       uint32_t generation,
                                       const struct agxw_g17_compute_registration *registration,
                                       uint8_t *desc_staging)
{
    return agxw_g17_compute_stage_slot(objects, owner, command, generation, 0u, 0, registration,
                                       desc_staging);
}

int agxw_g17_compute_stage_next(const struct agxw_g17_compute_objects *objects,
                                const struct agxw_g17_compute_owner *owner,
                                const struct agxw_g17_translated_compute *command,
                                uint32_t generation,
                                const struct agxw_g17_compute_registration *registration)
{
    return agxw_g17_compute_stage_slot(objects, owner, command, generation, 0u, 0, registration,
                                       NULL);
}

int agxw_g17_compute_publish_dispatch_ex(uint8_t *graph, uint32_t generation, int pipelined,
                                         const struct agxw_g17_compute_registration *registration)
{
    if (!agxw_g17_compute_generation_admitted(generation))
        return AGXW_G17_COMPUTE_EINVAL;
    if ((!pipelined && !counters_at(graph, agxw_g17_compute_pointer_head(generation - 1u))) ||
        !agxw_g17_compute_installed(graph, registration))
        return AGXW_G17_COMPUTE_EBUSY;
    put32(graph, POINTERS + 0x40u, agxw_g17_compute_pointer_head(generation));
    return 0;
}

int agxw_g17_compute_publish_dispatch(uint8_t *graph, uint32_t generation,
                                      const struct agxw_g17_compute_registration *registration)
{
    return agxw_g17_compute_publish_dispatch_ex(graph, generation, 0, registration);
}

void agxw_g17_compute_read_completion_slot(const struct agxw_g17_compute_objects *objects,
                                           const uint64_t signalled[2], uint32_t slot,
                                           struct agxw_g17_compute_completion *out)
{
    const size_t sched_off = agxw_g17_compute_slot_sched_offset(slot);
    const size_t sig_off = agxw_g17_compute_slot_signals_offset(slot);

    memset(out, 0, sizeof(*out));
    out->submitted = get32(objects->signals, 0);
    out->completed = get32(objects->descriptor, sched_off + 0xcu);
    out->linked = get32(objects->descriptor, sched_off + 0x94u);
    out->list[0] = get64(objects->list, 0);
    out->list[1] = get64(objects->list, 8);
    out->stamp = get32(objects->signals, sig_off + 0x40u);
    out->signalled[0] = signalled[0];
    out->signalled[1] = signalled[1];
}

void agxw_g17_compute_read_completion(const struct agxw_g17_compute_objects *objects,
                                      const uint64_t signalled[2],
                                      struct agxw_g17_compute_completion *out)
{
    agxw_g17_compute_read_completion_slot(objects, signalled, 0u, out);
}

int agxw_g17_compute_complete_slot(const struct agxw_g17_compute_objects *objects,
                                   const uint64_t signalled[2], uint32_t generation,
                                   uint32_t slot, int pipelined, int *done)
{
    struct agxw_g17_compute_completion c;
    const uint32_t want = generation * 0x100u;

    if (!agxw_g17_compute_generation_admitted(generation) || slot >= AGXW_G17_COMPUTE_MAX_INFLIGHT)
        return AGXW_G17_COMPUTE_EINVAL;
    agxw_g17_compute_read_completion_slot(objects, signalled, slot, &c);
    if (pipelined)
    {
        *done = c.submitted == 1u && c.completed == 1u && c.linked == 0u && c.stamp == want &&
                ((c.signalled[QUEUE_ID / 64u] >> (QUEUE_ID % 64u)) & 1u) != 0u;
    }
    else
    {
        *done = counters_at(objects->graph, agxw_g17_compute_pointer_head(generation)) &&
                agxw_g17_compute_complete_at(&c, LIST, (uint8_t)QUEUE_ID, want) != 0;
    }
    return 0;
}

int agxw_g17_compute_complete(const struct agxw_g17_compute_objects *objects,
                              const uint64_t signalled[2], uint32_t generation, int *done)
{
    return agxw_g17_compute_complete_slot(objects, signalled, generation, 0u, 0, done);
}

int agxw_g17_compute_read_timestamps_slot(const struct agxw_g17_compute_objects *objects,
                                          uint32_t slot, uint64_t *start_out,
                                          uint64_t *end_out)
{
    const size_t sig_off = agxw_g17_compute_slot_signals_offset(slot);
    if (objects == NULL || objects->signals == NULL || slot >= AGXW_G17_COMPUTE_MAX_INFLIGHT)
        return 0;
    if (start_out != NULL)
        *start_out = get64(objects->signals, sig_off + COMPUTE_TIMESTAMPS_OFF);
    if (end_out != NULL)
        *end_out = get64(objects->signals, sig_off + COMPUTE_TIMESTAMPS_OFF + 8u);
    return 1;
}

/* ---- resources.rs / live_boot.rs ----------------------------------------------------------- */

int agxw_g17_compute_session_admit(uint8_t application, uint8_t crashed,
                                   uint32_t common_owner_ready, uint32_t compute_generation,
                                   uint8_t owner_exists, uint32_t outer_head,
                                   uint32_t *generation)
{
    if (!application || crashed || common_owner_ready == 0u)
        return AGXW_G17_COMPUTE_ENOTSUPP;
    if (compute_generation >= AGXW_G17_MAX_GRAPHICS_GENERATION)
        return AGXW_G17_COMPUTE_EBUSY;
    if (compute_generation == 0u && (owner_exists || (uint64_t)outer_head + 2u > 256u))
        return AGXW_G17_COMPUTE_ENOTSUPP;
    *generation = compute_generation + 1u;
    return 0;
}

int agxw_g17_compute_install_record_ready(const uint8_t *graph)
{
    uint32_t c[3];
    agxw_g17_compute_counters(graph, c);
    return c[0] == 0u && c[1] == 0u && c[2] == 1u ? 0 : AGXW_G17_COMPUTE_EBUSY;
}

int agxw_g17_compute_outer_record(uint8_t dispatch, uint32_t generation,
                                  uint8_t out[AGXW_G17_COMPUTE_OUTER_RECORD_BYTES])
{
    const uint32_t head = agxw_g17_compute_pointer_head(dispatch ? generation : 0u);

    if (head > UINT16_MAX)
        return AGXW_G17_COMPUTE_EINVAL;
    memset(out, 0, AGXW_G17_COMPUTE_OUTER_RECORD_BYTES);
    put64(out, 8, agxw_g17_compute_queue_address());
    put32(out, 16, 2u);
    put16(out, 20, (uint16_t)head);
    out[22] = (uint8_t)QUEUE_ID;
    out[23] = 1u;
    return 0;
}
