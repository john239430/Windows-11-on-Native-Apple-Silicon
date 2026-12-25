/* SPDX-License-Identifier: MIT */
#include "agx_submission_materialize.h"

#include "agx_cmdstream.h"
#include "agx_buffer_slot.h"
#include "agx_queue_memory.h"

#include <string.h>

static const struct ntasi_agx_ver *submission_ver(uint32_t gpu_generation)
{
    return gpu_generation == NTASI_AGX_GPU_GENERATION_G13 ?
        &ntasi_agx_ver_g13_13_5 : &ntasi_agx_ver_g14x;
}

struct pass_state {
    uint32_t ordinal[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t ring_count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t counter;
};

/* Records the first refusal only: the earliest disagreement is the cause, and
 * later ones are consequences of it. */
static void diag_note(struct ntasi_agx_submission_materialize_diag *diag,
                      uint32_t site, uint32_t pipe, uint32_t expected,
                      uint32_t actual)
{
    if (diag == NULL || diag->site != NTASI_AGX_MATERIALIZE_SITE_NONE)
        return;
    diag->site = site;
    diag->pipe = pipe;
    diag->expected = expected;
    diag->actual = actual;
}

static uint64_t diag_clock(
    const struct ntasi_agx_submission_materialize_diag *diag)
{
    return diag != NULL && diag->read_clock != NULL ?
        diag->read_clock(diag->clock_context) : 0u;
}

static void diag_elapsed(
    struct ntasi_agx_submission_materialize_diag *diag,
    uint64_t *ticks, uint64_t start)
{
    uint64_t end;

    if (diag == NULL || diag->read_clock == NULL || ticks == NULL)
        return;
    end = diag_clock(diag);
    if (end >= start)
        *ticks += end - start;
}

static void diag_bytes_add(uint64_t *total, uint64_t bytes)
{
    if (total == NULL)
        return;
    *total = *total > UINT64_MAX - bytes ? UINT64_MAX : *total + bytes;
}

static bool global_binding_needs_initial_zero(uint16_t role)
{
    /* WorkCommands, microsequences, barriers, InitBuffer, and Scene are
     * complete records. Their serializers zero the exact record before
     * writing fields, so clearing them here would write every byte twice.
     * These three objects have no CPU serializer. Firmware or the GPU updates
     * them incrementally and therefore requires the Asahi array_empty zero
     * baseline before the ring can reference them. */
    return role == NTASI_AGX_MEMORY_COMPUTE_TIMESTAMPS ||
           role == NTASI_AGX_MEMORY_RENDER_TIMESTAMPS ||
           role == NTASI_AGX_MEMORY_CONTROL_WORD;
}

static void put_u64le(uint8_t *p, uint64_t value)
{
    volatile uint8_t *bytes = p;

    /* The command structures are packed and several u64 fields intentionally
     * start at a four-byte boundary (for example scene.stats at 0x3c).  A
     * plain pair of put_u32le calls is legal for the optimizer to merge into
     * one ARM64 `str xN`, which Windows faults with
     * STATUS_DATATYPE_MISALIGNMENT when alignment checking is enabled.  Keep
     * the accesses volatile and byte-sized so the generated KMD never relies
     * on the host CPU's unaligned-access policy. */
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
    bytes[4] = (uint8_t)(value >> 32);
    bytes[5] = (uint8_t)(value >> 40);
    bytes[6] = (uint8_t)(value >> 48);
    bytes[7] = (uint8_t)(value >> 56);
}

static void zero_packed_bytes(volatile uint8_t *bytes, size_t size)
{
    /* A packed firmware record is only byte-aligned.  A normal memset is
     * legal for Clang to fold together with the following field writes; the
     * .293 ARM64 build did exactly that and emitted STUR q0 at raw+0x11,
     * which Windows rejected with STATUS_DATATYPE_MISALIGNMENT.  Volatile
     * byte stores make the alignment contract part of the generated KMD. */
    while (size-- != 0)
        *bytes++ = 0;
}

static uint32_t stamp_advance(uint32_t stamp, uint32_t count)
{
    while (count-- != 0)
        stamp = ntasi_agx_stamp_next(stamp);
    return stamp;
}

static bool aligned_nonzero(uint64_t value, uint64_t alignment)
{
    return value != 0 && (value & (alignment - 1u)) == 0;
}

static bool stats_dva_valid(uint32_t pipe, uint64_t dva)
{
    /* GpuGlobalStatsVtx.stats is at outer+4; fragment is outer+8 and
     * compute has no wrapper. */
    return pipe < NTASI_AGX_QUEUE_PIPE_COUNT &&
        aligned_nonzero(dva, pipe == NTASI_AGX_PIPE_VERTEX ? 4u : 8u);
}

static int find_binding(
    const struct ntasi_agx_submission_binding_set *bindings,
    uint32_t command_index, uint16_t role,
    struct ntasi_agx_submission_binding *out)
{
    return ntasi_agx_submission_binding_find(
               bindings, (uint16_t)command_index, role, out) ==
           NTASI_AGX_SUBMISSION_BINDINGS_OK ?
        NTASI_AGX_SUBMISSION_MATERIALIZE_OK :
        NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_BINDING;
}

static struct ntasi_agx_g14x_render_blob render_blob(
    const struct ntasi_agx_submission_binding *binding)
{
    struct ntasi_agx_g14x_render_blob blob;

    blob.data = (uint8_t *)binding->cpu_address;
    blob.size = (size_t)binding->size;
    return blob;
}

static struct ntasi_agx_g14x_compute_blob compute_blob(
    const struct ntasi_agx_submission_binding *binding)
{
    struct ntasi_agx_g14x_compute_blob blob;

    blob.data = (uint8_t *)binding->cpu_address;
    blob.size = (size_t)binding->size;
    return blob;
}

static bool timestamp_pair_valid(
    const struct ntasi_kmd_uapi_timestamps *source,
    uint64_t start_dva, uint64_t end_dva)
{
    return ((source->start.handle == 0 && start_dva == 0) ||
            (source->start.handle != 0 && aligned_nonzero(start_dva, 8))) &&
           ((source->end.handle == 0 && end_dva == 0) ||
            (source->end.handle != 0 && aligned_nonzero(end_dva, 8)));
}

static int append_ring(struct pass_state *state, bool write,
                       struct ntasi_agx_submission_materialized *out,
                       uint32_t pipe, uint64_t dva)
{
    uint32_t index;

    if (pipe >= NTASI_AGX_QUEUE_PIPE_COUNT || !aligned_nonzero(dva, 8))
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE;
    index = state->ring_count[pipe];
    if (index >= NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_PLAN;
    if (write)
        out->ring_dva[pipe][index] = dva;
    state->ring_count[pipe]++;
    return NTASI_AGX_SUBMISSION_MATERIALIZE_OK;
}

static int event_addresses(
    const struct ntasi_agx_submission_queue_resources *resources,
    uint32_t slot, struct ntasi_agx_event_slot_addresses *out)
{
    return ntasi_agx_event_slot_query(&resources->events, slot, out) ==
           NTASI_AGX_EVENT_BACKING_OK ?
        NTASI_AGX_SUBMISSION_MATERIALIZE_OK :
        NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE;
}

static int explicit_barrier(
    const struct ntasi_agx_submit_hw_command *command,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_queue_resources *resources,
    struct pass_state *state, uint32_t command_index, uint32_t kind,
    uint32_t destination_pipe, uint32_t destination_stamp,
    bool write, struct ntasi_agx_submission_materialized *out)
{
    struct ntasi_agx_submission_binding binding;
    struct ntasi_agx_event_slot_addresses addresses;
    uint16_t role = kind == 0 ? NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER :
                                NTASI_AGX_MEMORY_EXPLICIT_CDM_BARRIER;
    uint16_t source_index = command->explicit_barrier_index[kind];
    uint32_t source_pipe = kind == 0 ? 1u : 2u;
    uint32_t source_ordinal;
    uint32_t source_stamp;
    uint32_t source_slot;
    uint8_t scratch[NTASI_AGX_G14X_BARRIER_SIZE];
    uint8_t *buffer;
    size_t length = NTASI_AGX_G14X_BARRIER_SIZE;
    int rc;

    if ((command->explicit_barrier_mask & (1u << kind)) == 0)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_OK;
    rc = find_binding(bindings, command_index, role, &binding);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;
    if (source_index == NTASI_KMD_UAPI_BARRIER_NONE)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_PLAN;
    if (source_index == 0) {
        if (!reservation->prior_event_valid[kind])
            return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESERVATION;
        source_slot = reservation->prior_event_slot[kind];
        source_stamp = reservation->prior_event_stamp[kind];
    } else {
        source_ordinal = source_index;
        if (source_ordinal > state->ordinal[source_pipe] ||
            (reservation->pipe_mask & (1u << source_pipe)) == 0)
            return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_PLAN;
        source_slot = reservation->event_slot[source_pipe];
        source_stamp = stamp_advance(
            reservation->start_stamp[source_pipe], source_ordinal);
    }
    rc = event_addresses(resources, source_slot, &addresses);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;
    buffer = write ? (uint8_t *)binding.cpu_address : scratch;
    /* internal_barrier_type = 1 for the explicit cross-command barrier, which
     * is also the one carrying uuid 0xffffbbbb (Asahi queue/mod.rs:806-816).
     * The internal render barrier below uses 0 instead. */
    if (ntasi_agx_pack_barrier(
            submission_ver(resources->gpu_generation),
            addresses.firmware_stamp_dva,
            source_stamp, source_slot, destination_stamp, 0xffffbbbbu, 1u,
            buffer, &length) != NTASI_AGX_OK ||
        length != NTASI_AGX_G14X_BARRIER_SIZE)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_SERIALIZER;
    return append_ring(state, write, out, destination_pipe, binding.dva);
}

static int scene_build(
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_command_memory *memory,
    uint32_t gpu_generation, uint32_t command_index, uint32_t scene_slot,
    struct ntasi_agx_g14x_render_scene *scene,
    struct ntasi_agx_submission_binding *scene_binding,
    bool write)
{
    bool g13 = gpu_generation == NTASI_AGX_GPU_GENERATION_G13;
    struct ntasi_agx_submission_binding control;
    struct ntasi_agx_submission_binding user;
    struct ntasi_agx_submission_binding heapmeta;
    struct ntasi_agx_submission_binding tilemap;
    struct ntasi_agx_submission_binding preempt;
    struct ntasi_agx_submission_binding cluster_tilemaps;
    struct ntasi_agx_submission_binding cluster_meta;
    struct ntasi_agx_submission_binding tpc;
    uint8_t *raw;
    int rc;

#define FIND(role, target)                                                       \
    do {                                                                          \
        rc = find_binding(bindings, command_index, (role), &(target));            \
        if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)                            \
            return rc;                                                            \
    } while (0)
    FIND(NTASI_AGX_MEMORY_SCENE, *scene_binding);
    if (!g13)
        FIND(NTASI_AGX_MEMORY_CONTROL_WORD, control);
    FIND(NTASI_AGX_MEMORY_USER_BUFFER, user);
    FIND(NTASI_AGX_MEMORY_TVB_HEAPMETA, heapmeta);
    FIND(NTASI_AGX_MEMORY_TVB_TILEMAP, tilemap);
    FIND(NTASI_AGX_MEMORY_RENDER_PREEMPT, preempt);
    FIND(NTASI_AGX_MEMORY_TPC, tpc);
    memset(&cluster_tilemaps, 0, sizeof(cluster_tilemaps));
    memset(&cluster_meta, 0, sizeof(cluster_meta));
    if (memory->tile_info.measured_clusters > 1) {
        FIND(NTASI_AGX_MEMORY_CLUSTER_TILEMAPS, cluster_tilemaps);
        FIND(NTASI_AGX_MEMORY_CLUSTER_META, cluster_meta);
    }
#undef FIND

    if (scene_slot >= NTASI_AGX_BUFFER_SLOT_COUNT ||
        resources->tvb_block_count < memory->tile_info.min_tvb_blocks ||
        scene_binding->size < NTASI_AGX_G13_SCENE_SIZE ||
        (!g13 && control.size < sizeof(uint32_t)) ||
        user.size < (memory->tile_info.measured_clusters > 1 ? 0x10080u : 0x80u) ||
        heapmeta.size < memory->tile_info.heapmeta_size ||
        tilemap.size < memory->tile_info.tilemap_size ||
        preempt.size < ntasi_agx_render_preempt_size(
                             gpu_generation,
                             memory->tile_info.measured_clusters) ||
        tpc.size < memory->tile_info.tpc_allocation_size ||
        !aligned_nonzero(resources->buffer_info_dva, 8) ||
        !aligned_nonzero(resources->buffer_kernel_dva, 8) ||
        !aligned_nonzero(resources->buffer_stats_dva, 8))
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE;

    memset(scene, 0, sizeof(*scene));
    scene->buffer_slot = scene_slot;
    scene->buffer_info_dva = resources->buffer_info_dva;
    scene->scene_dva = scene_binding->dva;
    scene->kernel_buffer_dva = resources->buffer_kernel_dva;
    scene->tilemap_dva = tilemap.dva;
    scene->cluster_tilemaps_dva = cluster_tilemaps.dva;
    scene->tpc_dva = tpc.dva;
    scene->heapmeta_dva = heapmeta.dva;
    scene->layermeta_dva = heapmeta.dva + 0x200u;
    scene->cluster_layermeta_dva = cluster_meta.dva;
    scene->cluster_meta1_dva = cluster_meta.dva +
        memory->tile_info.cluster_meta1_offset;
    scene->cluster_meta2_dva = cluster_meta.dva +
        memory->tile_info.cluster_meta2_offset;
    scene->cluster_meta3_dva = cluster_meta.dva +
        memory->tile_info.cluster_meta3_offset;
    scene->cluster_meta4_dva = cluster_meta.dva +
        memory->tile_info.cluster_meta4_offset;
    scene->preempt_dva = preempt.dva;
    scene->preempt_size = preempt.size;

    if (!write)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_OK;
    raw = (uint8_t *)scene_binding->cpu_address;
    zero_packed_bytes(raw, NTASI_AGX_G13_SCENE_SIZE);
    if (g13) {
        put_u64le(raw + 0x18, user.dva);
        put_u64le(raw + 0x2c, resources->buffer_stats_dva);
        return NTASI_AGX_SUBMISSION_MATERIALIZE_OK;
    }
    put_u64le(raw + 0x00, control.dva);
    put_u64le(raw + 0x08, control.dva);
    put_u64le(raw + 0x28, user.dva);
    /* stats belongs at 0x3c, NOT 0x40. Every field of this struct is packed
     * (Asahi types are `#[repr(C, packed(1))]`), so `unk_20` is a bare u32 and
     * the V13_3 insertion that follows it starts at 0x34, not 0x38:
     *
     *   0x00 control_word   0x08 control_word2   0x10 pass_page_count
     *   0x14 unk_4          0x18 unk_8 (u64)     0x20 unk_10 (u64)
     *   0x28 user_buffer    0x30 unk_20 (u32)    0x34 unk_28 (u64, V>=13_3)
     *   0x3c stats          0x44 total_page_count            -> size 0x48
     *
     * Asahi names the V13_3 field `unk_28` and m1n1 does too, which reads like
     * it sits at 0x28 with a 4-byte hole in front -- that is what produced the
     * old 0x40. It does not: in the pre-V13_3 layout the trailing G<G14X pads
     * `unk_30`/`unk_38` land exactly on 0x30/0x38 only if stats immediately
     * follows `unk_20`, so the V13_3 field is really inserted at 0x24 (base)
     * and every name after it is stale by 8. m1n1's BufferThing types `unk_20`
     * as Int32ul independently, so both references agree on 0x3c.
     *
     * Writing it at 0x40 left the firmware reading `stats` as
     * (low32(stats_dva) << 32) -- a wild pointer -- and reading
     * `total_page_count` out of high32(stats_dva) instead of zero. */
    put_u64le(raw + 0x3c, resources->buffer_stats_dva);
    /* materialize_ex cleared every submission-lifetime binding after the
     * read-only validation pass and before this write pass. That single clear
     * is the Windows equivalent of Asahi's array_empty_tagged allocation: it
     * covers recycled tilemap, heapmeta/layermeta, control, user, preempt and
     * cluster storage exactly once before firmware can see it. Clearing those
     * same full ranges again here consumed the dominant measured submit phase.
     *
     * The queue-retained TPC is deliberately outside both binding arrays. A
     * fresh TPC generation is cleared by its allocator; a retained generation
     * must survive slot rebinds. The small packed scene record is still cleared
     * with byte stores above because its unaligned fields have a separate ARM64
     * code-generation constraint. */
    return NTASI_AGX_SUBMISSION_MATERIALIZE_OK;
}

static int process_compute(
    const struct ntasi_agx_submit_hw_command *command,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps *timestamps,
    struct pass_state *state, uint32_t command_index, bool write,
    struct ntasi_agx_submission_materialized *out)
{
    struct ntasi_agx_submission_binding work;
    struct ntasi_agx_submission_binding micro;
    struct ntasi_agx_submission_binding internal_ts;
    struct ntasi_agx_submission_binding preempt;
    struct ntasi_agx_event_slot_addresses event;
    struct ntasi_agx_g14x_compute_config config;
    struct ntasi_agx_g14x_compute_buffers buffers;
    uint32_t stamp = stamp_advance(
        reservation->start_stamp[2], state->ordinal[2] + 1u);
    uint64_t event_seq = reservation->start_event_seq[2] + state->ordinal[2];
    int rc;

    rc = explicit_barrier(command, bindings, reservation, resources, state,
                          command_index, 0, 2, stamp, write, out);
    if (rc == NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        rc = explicit_barrier(command, bindings, reservation, resources, state,
                              command_index, 1, 2, stamp, write, out);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;
    if (find_binding(bindings, command_index, NTASI_AGX_MEMORY_COMPUTE_WORK,
                     &work) != NTASI_AGX_SUBMISSION_MATERIALIZE_OK ||
        find_binding(bindings, command_index,
                     NTASI_AGX_MEMORY_COMPUTE_MICROSEQ,
                     &micro) != NTASI_AGX_SUBMISSION_MATERIALIZE_OK ||
        find_binding(bindings, command_index,
                     NTASI_AGX_MEMORY_COMPUTE_TIMESTAMPS,
                     &internal_ts) != NTASI_AGX_SUBMISSION_MATERIALIZE_OK ||
        find_binding(bindings, command_index,
                     NTASI_AGX_MEMORY_COMPUTE_PREEMPT,
                     &preempt) != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_BINDING;
    rc = event_addresses(resources, reservation->event_slot[2], &event);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;

    memset(&config, 0, sizeof(config));
    memset(&buffers, 0, sizeof(buffers));
    config.gpu_generation = resources->gpu_generation;
    config.work_command_dva = work.dva;
    config.microsequence_dva = micro.dva;
    config.notifier_dva = resources->notifier_dva;
    config.queue_info_dva = resources->queue_info_dva[2];
    config.stats_dva = resources->stats_dva[2];
    config.preempt_dva = preempt.dva;
    config.preempt_size = preempt.size;
    config.timestamps_dva = internal_ts.dva;
    config.stamp_dva = event.driver_stamp_dva;
    config.fw_stamp_dva = event.firmware_stamp_dva;
    config.queue_id = resources->firmware_queue_id;
    config.vm_slot = resources->vm_slot;
    config.counter = state->counter++;
    config.event_seq = event_seq;
    config.stamp_value = stamp;
    config.event_slot = reservation->event_slot[2];
    config.flush_stamps = command->flush_stamps;
    config.cdm_ctrl_stream_base = command->payload.compute.cdm_ctrl_stream_base;
    config.cdm_ctrl_stream_end = command->payload.compute.cdm_ctrl_stream_end;
    config.usc_exec_base = resources->usc_exec_base;
    config.helper_binary = command->payload.compute.helper.binary;
    config.helper_data = command->payload.compute.helper.data;
    config.helper_cfg = command->payload.compute.helper.cfg;
    config.sampler_heap = command->payload.compute.sampler_heap;
    config.sampler_count = command->payload.compute.sampler_count;
    config.user_timestamp_start_dva = timestamps->compute_start_dva;
    config.user_timestamp_end_dva = timestamps->compute_end_dva;
    config.attachments = &command->attachments[0];
    buffers.work_command = compute_blob(&work);
    buffers.microsequence = compute_blob(&micro);
    rc = write ? ntasi_agx_g14x_compute_work_init(&config, &buffers) :
                 ntasi_agx_g14x_compute_work_validate(&config, &buffers);
    if (rc != NTASI_AGX_COMPUTE_WORK_OK)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_SERIALIZER;
    rc = append_ring(state, write, out, 2, work.dva);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;
    if (write) {
        out->commands[command_index].work_dva[0] = work.dva;
        out->commands[command_index].stamp[0] = stamp;
        out->commands[command_index].event_seq[0] = event_seq;
        out->commands[command_index].scene_slot = UINT32_MAX;
    }
    state->ordinal[2]++;
    return NTASI_AGX_SUBMISSION_MATERIALIZE_OK;
}

static int process_render(
    const struct ntasi_agx_submit_hw_command *command,
    const struct ntasi_agx_submission_command_memory *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps *timestamps,
    uint32_t scene_slot, struct pass_state *state, uint32_t command_index,
    bool write, struct ntasi_agx_submission_materialized *out)
{
    struct ntasi_agx_submission_binding barrier;
    struct ntasi_agx_submission_binding internal_ts;
    struct ntasi_agx_submission_binding vertex_work;
    struct ntasi_agx_submission_binding vertex_micro;
    struct ntasi_agx_submission_binding fragment_work;
    struct ntasi_agx_submission_binding fragment_micro;
    struct ntasi_agx_submission_binding aux_fb;
    struct ntasi_agx_submission_binding scene_binding;
    struct ntasi_agx_submission_binding init_buffer;
    struct ntasi_agx_event_slot_addresses vertex_event;
    struct ntasi_agx_event_slot_addresses fragment_event;
    struct ntasi_agx_g14x_render_scene scene;
    struct ntasi_agx_g14x_vertex_config vertex;
    struct ntasi_agx_g14x_fragment_config fragment;
    const struct ntasi_agx_submit_attachment_set empty_fragment_attachments =
        {0};
    struct ntasi_agx_g14x_vertex_buffers vertex_buffers;
    struct ntasi_agx_g14x_fragment_buffers fragment_buffers;
    uint32_t vertex_stamp = stamp_advance(
        reservation->start_stamp[0], state->ordinal[0] + 1u);
    uint32_t fragment_stamp = stamp_advance(
        reservation->start_stamp[1], state->ordinal[1] + 1u);
    uint64_t vertex_seq = reservation->start_event_seq[0] + state->ordinal[0];
    uint64_t fragment_seq = reservation->start_event_seq[1] + state->ordinal[1];
    uint8_t scratch[NTASI_AGX_G14X_BARRIER_SIZE];
    uint8_t *barrier_bytes;
    size_t barrier_length = sizeof(scratch);
    int rc;

    memset(&init_buffer, 0, sizeof(init_buffer));

    rc = explicit_barrier(command, bindings, reservation, resources, state,
                          command_index, 0, 0, vertex_stamp, write, out);
    if (rc == NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        rc = explicit_barrier(command, bindings, reservation, resources, state,
                              command_index, 1, 0, vertex_stamp, write, out);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;
#define FIND(role, target)                                                       \
    do {                                                                          \
        rc = find_binding(bindings, command_index, (role), &(target));            \
        if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)                            \
            return rc;                                                            \
    } while (0)
    FIND(NTASI_AGX_MEMORY_RENDER_INTERNAL_BARRIER, barrier);
    FIND(NTASI_AGX_MEMORY_RENDER_TIMESTAMPS, internal_ts);
    FIND(NTASI_AGX_MEMORY_VERTEX_WORK, vertex_work);
    FIND(NTASI_AGX_MEMORY_VERTEX_MICROSEQ, vertex_micro);
    FIND(NTASI_AGX_MEMORY_FRAGMENT_WORK, fragment_work);
    FIND(NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ, fragment_micro);
    FIND(NTASI_AGX_MEMORY_AUX_FB, aux_fb);
    if (memory->emit_init_buffer)
        FIND(NTASI_AGX_MEMORY_INIT_BUFFER, init_buffer);
#undef FIND
    rc = event_addresses(resources, reservation->event_slot[0], &vertex_event);
    if (rc == NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        rc = event_addresses(resources, reservation->event_slot[1],
                             &fragment_event);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;
    rc = scene_build(bindings, resources, memory, resources->gpu_generation,
                     command_index, scene_slot, &scene, &scene_binding, write);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;

    barrier_bytes = write ? (uint8_t *)barrier.cpu_address : scratch;
    /* The INTERNAL render barrier: queued on the fragment pipe so 3D waits for
     * the vertex stamp. uuid = 0 (Asahi's uuid_3d) and internal_barrier_type =
     * 0, both distinct from the explicit barrier above
     * (Asahi queue/render.rs:358-368). */
    if (ntasi_agx_pack_barrier(
            submission_ver(resources->gpu_generation),
            vertex_event.firmware_stamp_dva,
            vertex_stamp, reservation->event_slot[0], fragment_stamp, 0, 0u,
            barrier_bytes, &barrier_length) != NTASI_AGX_OK ||
        barrier_length != NTASI_AGX_G14X_BARRIER_SIZE)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_SERIALIZER;

    memset(&vertex, 0, sizeof(vertex));
    memset(&fragment, 0, sizeof(fragment));
    memset(&vertex_buffers, 0, sizeof(vertex_buffers));
    memset(&fragment_buffers, 0, sizeof(fragment_buffers));
    vertex.gpu_generation = resources->gpu_generation;
    vertex.core_mask[0] = resources->core_mask[0];
    vertex.core_mask[1] = resources->core_mask[1];
    fragment.gpu_generation = resources->gpu_generation;
    vertex.render = &command->payload.render;
    vertex.tile_info = &memory->tile_info;
    vertex.scene = &scene;
    vertex.attachments = &command->attachments[0];
    vertex.work_command_dva = vertex_work.dva;
    vertex.microsequence_dva = vertex_micro.dva;
    vertex.notifier_dva = resources->notifier_dva;
    vertex.queue_info_dva = resources->queue_info_dva[0];
    vertex.stats_dva = resources->stats_dva[0];
    vertex.timestamps_dva = internal_ts.dva;
    vertex.stamp_dva = vertex_event.driver_stamp_dva;
    vertex.fw_stamp_dva = vertex_event.firmware_stamp_dva;
    vertex.queue_id = resources->firmware_queue_id;
    vertex.vm_slot = resources->vm_slot;
    vertex.counter = state->counter + 1u;
    vertex.event_seq = vertex_seq;
    vertex.stamp_value = vertex_stamp;
    vertex.event_slot = reservation->event_slot[0];
    vertex.fragment_stamp_value = fragment_stamp;
    vertex.fragment_event_slot = reservation->event_slot[1];
    vertex.flush_stamps = command->flush_stamps;
    vertex.usc_exec_base = resources->usc_exec_base;
    vertex.user_timestamp_start_dva = timestamps->vertex_start_dva;
    vertex.user_timestamp_end_dva = timestamps->vertex_end_dva;
    vertex_buffers.work_command = render_blob(&vertex_work);
    vertex_buffers.microsequence = render_blob(&vertex_micro);

    fragment.render = &command->payload.render;
    fragment.tile_info = &memory->tile_info;
    fragment.scene = &scene;
    fragment.attachments = resources->suppress_fragment_attachments != 0u ?
        &empty_fragment_attachments : &command->attachments[1];
    fragment.work_command_dva = fragment_work.dva;
    fragment.microsequence_dva = fragment_micro.dva;
    fragment.aux_fb_dva = aux_fb.dva;
    fragment.notifier_dva = resources->notifier_dva;
    fragment.queue_info_dva = resources->queue_info_dva[1];
    fragment.stats_dva = resources->stats_dva[1];
    fragment.timestamps_dva = internal_ts.dva;
    fragment.stamp_dva = fragment_event.driver_stamp_dva;
    fragment.fw_stamp_dva = fragment_event.firmware_stamp_dva;
    fragment.queue_id = resources->firmware_queue_id;
    fragment.vm_slot = resources->vm_slot;
    fragment.counter = state->counter;
    fragment.event_seq = fragment_seq;
    fragment.stamp_value = fragment_stamp;
    fragment.event_slot = reservation->event_slot[1];
    fragment.flush_stamps = command->flush_stamps;
    fragment.usc_exec_base = resources->usc_exec_base;
    fragment.user_timestamp_start_dva = timestamps->fragment_start_dva;
    fragment.user_timestamp_end_dva = timestamps->fragment_end_dva;
    fragment_buffers.work_command = render_blob(&fragment_work);
    fragment_buffers.microsequence = render_blob(&fragment_micro);

    rc = write ? ntasi_agx_g14x_vertex_work_init(&vertex, &vertex_buffers) :
                 ntasi_agx_g14x_vertex_work_validate(&vertex, &vertex_buffers);
    if (rc != NTASI_AGX_RENDER_WORK_OK)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_SERIALIZER;
    rc = write ? ntasi_agx_g14x_fragment_work_init(
                     &fragment, &fragment_buffers) :
                 ntasi_agx_g14x_fragment_work_validate(
                     &fragment, &fragment_buffers);
    if (rc != NTASI_AGX_RENDER_WORK_OK)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_SERIALIZER;
    rc = append_ring(state, write, out, 1, barrier.dva);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;
    if (memory->emit_init_buffer) {
        struct ntasi_agx_g14x_init_buffer_config init;

        memset(&init, 0, sizeof(init));
        init.vm_slot = resources->vm_slot;
        init.buffer_slot = scene_slot;
        init.block_count = resources->tvb_block_count;
        init.buffer_info_dva = resources->buffer_info_dva;
        init.vertex_stamp_value = vertex_stamp;
        if (write) {
            if (ntasi_agx_g14x_init_buffer_init(
                    &init, render_blob(&init_buffer)) !=
                NTASI_AGX_RENDER_WORK_OK)
                return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_SERIALIZER;
        } else {
            uint8_t init_scratch[NTASI_AGX_G14X_INIT_BUFFER_SIZE];
            struct ntasi_agx_g14x_render_blob blob = {
                init_scratch, sizeof(init_scratch)};

            if (ntasi_agx_g14x_init_buffer_init(&init, blob) !=
                NTASI_AGX_RENDER_WORK_OK)
                return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_SERIALIZER;
        }
        rc = append_ring(state, write, out, 0, init_buffer.dva);
        if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
            return rc;
    }
    rc = append_ring(state, write, out, 0, vertex_work.dva);
    if (rc == NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        rc = append_ring(state, write, out, 1, fragment_work.dva);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;
    if (write) {
        out->commands[command_index].work_dva[0] = vertex_work.dva;
        out->commands[command_index].work_dva[1] = fragment_work.dva;
        out->commands[command_index].stamp[0] = vertex_stamp;
        out->commands[command_index].stamp[1] = fragment_stamp;
        out->commands[command_index].event_seq[0] = vertex_seq;
        out->commands[command_index].event_seq[1] = fragment_seq;
        out->commands[command_index].scene_slot = scene_slot;
    }
    state->counter += 2u;
    state->ordinal[0]++;
    state->ordinal[1]++;
    return NTASI_AGX_SUBMISSION_MATERIALIZE_OK;
}

static int validate_topology(
    struct ntasi_agx_submission_materialize_diag *diag,
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps *timestamps,
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS])
{
    uint32_t command_count[3];
    uint8_t pipe_mask = 0;

    if (submit == NULL || memory == NULL || bindings == NULL ||
        reservation == NULL || resources == NULL || timestamps == NULL ||
        scene_slot == NULL || submit->hardware_command_count == 0 ||
        submit->hardware_command_count != memory->command_count ||
        bindings->command_count != memory->command_count ||
        reservation->token == 0 || reservation->queue_id != resources->queue_id ||
        memory->gpu_generation != resources->gpu_generation ||
        resources->queue_id == 0 || resources->firmware_queue_id < 2u ||
        resources->vm_slot == 0 ||
        resources->vm_slot >= 64 || resources->tvb_block_count == 0 ||
        resources->tvb_block_count > NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS ||
        !aligned_nonzero(resources->notifier_dva, 8) ||
        !aligned_nonzero(resources->usc_exec_base, 8))
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_ARGUMENT;
    for (uint32_t pipe = 0; pipe < 3; pipe++) {
        command_count[pipe] = submit->command_count[pipe];
        if (submit->command_count[pipe] != 0)
            pipe_mask |= (uint8_t)(1u << pipe);
        if (submit->command_count[pipe] != 0 &&
            (!aligned_nonzero(resources->queue_info_dva[pipe], 8) ||
             !stats_dva_valid(pipe, resources->stats_dva[pipe])))
            return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE;
    }
    for (uint32_t i = 0; i < memory->command_count; i++) {
        bool render = submit->commands[i].cmd_type ==
                      NTASI_KMD_UAPI_CMD_RENDER;

        if (render && memory->commands[i].emit_init_buffer)
            command_count[0]++;
        if (memory->commands[i].explicit_barrier_mask !=
            submit->commands[i].explicit_barrier_mask ||
            (render ? scene_slot[i] >= NTASI_AGX_BUFFER_SLOT_COUNT :
                      scene_slot[i] != UINT32_MAX))
            return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_PLAN;
        if (render) {
            if (!timestamp_pair_valid(&submit->commands[i].payload.render.ts_vtx,
                                      timestamps[i].vertex_start_dva,
                                      timestamps[i].vertex_end_dva) ||
                !timestamp_pair_valid(&submit->commands[i].payload.render.ts_frag,
                                      timestamps[i].fragment_start_dva,
                                      timestamps[i].fragment_end_dva) ||
                timestamps[i].compute_start_dva != 0 ||
                timestamps[i].compute_end_dva != 0)
                return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE;
        } else if (submit->commands[i].cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE) {
            if (!timestamp_pair_valid(&submit->commands[i].payload.compute.ts,
                                      timestamps[i].compute_start_dva,
                                      timestamps[i].compute_end_dva) ||
                timestamps[i].vertex_start_dva != 0 ||
                timestamps[i].vertex_end_dva != 0 ||
                timestamps[i].fragment_start_dva != 0 ||
                timestamps[i].fragment_end_dva != 0)
                return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE;
        } else {
            return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_PLAN;
        }
    }
    if (reservation->pipe_mask != pipe_mask) {
        diag_note(diag, NTASI_AGX_MATERIALIZE_SITE_PIPE_MASK, 0,
                  reservation->pipe_mask, pipe_mask);
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESERVATION;
    }
    for (uint32_t pipe = 0; pipe < 3; pipe++) {
        if (reservation->command_count[pipe] != command_count[pipe]) {
            diag_note(diag, NTASI_AGX_MATERIALIZE_SITE_TOPO_COMMANDS, pipe,
                      reservation->command_count[pipe], command_count[pipe]);
            return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESERVATION;
        }
        if (reservation->event_count[pipe] != submit->event_count[pipe]) {
            diag_note(diag, NTASI_AGX_MATERIALIZE_SITE_TOPO_EVENTS, pipe,
                      reservation->event_count[pipe], submit->event_count[pipe]);
            return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESERVATION;
        }
        if ((pipe_mask & (1u << pipe)) != 0 &&
            reservation->event_slot[pipe] >= NTASI_AGX_EVENT_SLOT_COUNT) {
            diag_note(diag, NTASI_AGX_MATERIALIZE_SITE_EVENT_SLOT, pipe,
                      NTASI_AGX_EVENT_SLOT_COUNT,
                      reservation->event_slot[pipe]);
            return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESERVATION;
        }
    }
    return NTASI_AGX_SUBMISSION_MATERIALIZE_OK;
}

static int run_pass(
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps *timestamps,
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS], bool write,
    struct ntasi_agx_submission_materialized *out,
    struct ntasi_agx_submission_materialize_diag *diag)
{
    struct pass_state state;
    uint32_t render_count = 0u;
    int rc;

    memset(&state, 0, sizeof(state));
    state.counter = resources->counter_base;
    for (uint32_t i = 0; i < submit->hardware_command_count; i++) {
        if (submit->commands[i].cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE)
            rc = process_compute(&submit->commands[i], bindings, reservation,
                                 resources, &timestamps[i], &state, i,
                                 write, out);
        else {
            render_count++;
            rc = process_render(&submit->commands[i], &memory->commands[i],
                                bindings, reservation, resources,
                                &timestamps[i], scene_slot[i], &state, i,
                                write, out);
        }
        if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
            return rc;
    }
    for (uint32_t pipe = 0; pipe < 3; pipe++) {
        if (state.ring_count[pipe] != reservation->command_count[pipe]) {
            diag_note(diag, NTASI_AGX_MATERIALIZE_SITE_RING_COUNT, pipe,
                      reservation->command_count[pipe], state.ring_count[pipe]);
            return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESERVATION;
        }
        if (state.ordinal[pipe] != reservation->event_count[pipe]) {
            diag_note(diag, NTASI_AGX_MATERIALIZE_SITE_ORDINAL, pipe,
                      reservation->event_count[pipe], state.ordinal[pipe]);
            return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESERVATION;
        }
        if (write)
            out->ring_count[pipe] = state.ring_count[pipe];
    }
    if (write) {
        out->counter_end = state.counter;
        /* Carried, not recomputed: submit->notification_count is the value
         * the plan already derived per command kind (2 per render, 1 per
         * compute), and deriving it a second time here would be a second
         * chance to get it wrong. */
        out->notification_count = submit->notification_count;
        out->render_count = render_count;
    }
    return NTASI_AGX_SUBMISSION_MATERIALIZE_OK;
}

int ntasi_agx_submission_materialize_ex(
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps *timestamps,
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    struct ntasi_agx_submission_materialized *out,
    struct ntasi_agx_submission_materialize_diag *diag)
{
    uint64_t start;
    int rc;

    if (out == NULL)
        return NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_ARGUMENT;
    if (diag != NULL) {
        diag->validate_ticks = 0u;
        diag->dry_run_ticks = 0u;
        diag->global_clear_ticks = 0u;
        diag->vm_clear_ticks = 0u;
        diag->write_run_ticks = 0u;
        diag->global_clear_bytes = 0u;
        diag->vm_clear_bytes = 0u;
    }
    start = diag_clock(diag);
    rc = validate_topology(diag, submit, memory, bindings, reservation, resources,
                           timestamps, scene_slot);
    diag_elapsed(diag, diag != NULL ? &diag->validate_ticks : NULL, start);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;
    start = diag_clock(diag);
    rc = run_pass(submit, memory, bindings, reservation, resources,
                  timestamps, scene_slot, false, NULL, diag);
    diag_elapsed(diag, diag != NULL ? &diag->dry_run_ticks : NULL, start);
    if (rc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
        return rc;

    /* Every writer below was validated in the first deterministic pass.
     * Linux's array_empty/new_default objects begin zeroed. Preserve that
     * contract for GPU/FW output objects, while leaving complete CPU-authored
     * records to their serializers' own exact zero-and-write pass. The
     * retained queue TPC generation is intentionally not part of vm[] and is
     * cleared only when a fresh generation is allocated. */
    start = diag_clock(diag);
    for (uint32_t i = 0; i < bindings->global_count; i++) {
        if (!global_binding_needs_initial_zero(bindings->global[i].role))
            continue;
        memset((void *)bindings->global[i].cpu_address, 0,
               (size_t)bindings->global[i].size);
        if (diag != NULL)
            diag_bytes_add(
                &diag->global_clear_bytes, bindings->global[i].size);
    }
    diag_elapsed(diag, diag != NULL ? &diag->global_clear_ticks : NULL,
                 start);
    start = diag_clock(diag);
    for (uint32_t i = 0; i < bindings->vm_count; i++) {
        memset((void *)bindings->vm[i].binding.cpu_address, 0,
               (size_t)bindings->vm[i].binding.size);
        if (diag != NULL)
            diag_bytes_add(
                &diag->vm_clear_bytes, bindings->vm[i].binding.size);
    }
    diag_elapsed(diag, diag != NULL ? &diag->vm_clear_ticks : NULL, start);
    memset(out, 0, sizeof(*out));
    start = diag_clock(diag);
    rc = run_pass(submit, memory, bindings, reservation, resources,
                  timestamps, scene_slot, true, out, diag);
    diag_elapsed(diag, diag != NULL ? &diag->write_run_ticks : NULL, start);
    return rc;
}

/* Compatibility entry point: same behaviour, no failure-site reporting. */
int ntasi_agx_submission_materialize(
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps *timestamps,
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    struct ntasi_agx_submission_materialized *out)
{
    return ntasi_agx_submission_materialize_ex(
        submit, memory, bindings, reservation, resources, timestamps,
        scene_slot, out, NULL);
}
