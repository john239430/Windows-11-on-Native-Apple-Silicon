/* SPDX-License-Identifier: MIT */
#include "agx_submission_materialize.h"
#include "agx_cmdstream.h"
#include "agx_queue_memory.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fixture {
    struct ntasi_agx_submit_plan submit;
    struct ntasi_agx_submission_memory_plan memory;
    struct ntasi_agx_submission_binding *global;
    struct ntasi_agx_submission_indexed_binding *vm;
    struct ntasi_agx_submission_binding tpc;
    struct ntasi_agx_submission_binding_set *bindings;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_submission_queue_resources resources;
    struct ntasi_agx_submission_user_timestamps timestamps[2];
    uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    struct ntasi_agx_submission_materialized *result;
    uint32_t vm_count;
};

struct stream_builder {
    uint8_t data[2048];
    size_t size;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-submission-materialize: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64le(const uint8_t *p)
{
    return (uint64_t)get_u32le(p) | ((uint64_t)get_u32le(p + 4) << 32);
}

static int all_zero(const uint8_t *p, size_t size)
{
    size_t i;

    for (i = 0; i < size; i++) {
        if (p[i] != 0)
            return 0;
    }
    return 1;
}

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static uint64_t test_clock(void *context)
{
    uint64_t *tick = context;

    return (*tick)++;
}

static void stream_append(struct stream_builder *builder, uint16_t type,
                          uint16_t vdm_barrier, const void *payload,
                          uint16_t payload_size)
{
    struct ntasi_kmd_uapi_cmd_header header = {
        .cmd_type = type,
        .size = payload_size,
        .vdm_barrier = vdm_barrier,
        .cdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE,
    };

    check(builder->size + sizeof(header) + payload_size <=
              sizeof(builder->data),
          "attachment stream fixture capacity");
    memcpy(builder->data + builder->size, &header, sizeof(header));
    builder->size += sizeof(header);
    if (payload_size != 0u) {
        memcpy(builder->data + builder->size, payload, payload_size);
        builder->size += payload_size;
    }
}

static struct ntasi_kmd_uapi_cmd_render valid_render(void)
{
    struct ntasi_kmd_uapi_cmd_render render;

    memset(&render, 0, sizeof(render));
    render.vdm_ctrl_stream_base = UINT64_C(0x700000000);
    render.vertex_helper.binary = 0x98001;
    render.vertex_helper.cfg = 0x40;
    render.vertex_helper.data = UINT64_C(0x700010000);
    render.fragment_helper.binary = 0xa8001;
    render.fragment_helper.cfg = 0x80;
    render.fragment_helper.data = UINT64_C(0x700020000);
    render.isp_scissor_base = UINT64_C(0x700030000);
    render.isp_dbias_base = UINT64_C(0x700040000);
    render.isp_oclqry_base = UINT64_C(0x700050000);
    render.width_px = 1920;
    render.height_px = 1080;
    render.layers = 1;
    render.utile_width_px = 32;
    render.utile_height_px = 32;
    render.samples = 1;
    render.sample_size_B = 4;
    return render;
}

static struct ntasi_kmd_uapi_cmd_compute valid_compute(void)
{
    struct ntasi_kmd_uapi_cmd_compute compute;

    memset(&compute, 0, sizeof(compute));
    compute.cdm_ctrl_stream_base = UINT64_C(0x710000000);
    compute.cdm_ctrl_stream_end = UINT64_C(0x710001000);
    compute.helper.binary = 0x98001;
    compute.helper.cfg = 0x40;
    compute.helper.data = UINT64_C(0x710010000);
    return compute;
}

static void allocation_init(struct ntasi_agx_submission_binding *binding,
                            uint64_t dva, uint64_t size, uint64_t alignment,
                            uint16_t role, uint16_t command_index,
                            uint8_t memory_class, uint8_t lifetime)
{
    uint64_t reserved = align_up(size, alignment < 0x80 ? 0x80 : alignment);

    binding->dva = align_up(dva, alignment);
    binding->reserved_size = reserved;
    binding->size = size;
    binding->cpu_address = (uintptr_t)aligned_alloc(
        (size_t)alignment, (size_t)reserved);
    binding->role = role;
    binding->command_index = command_index;
    binding->memory_class = memory_class;
    binding->lifetime = lifetime;
    check(binding->cpu_address != 0, "allocate fixture binding");
    memset((void *)binding->cpu_address, 0, (size_t)reserved);
}

static struct fixture *fixture_new_internal(bool parsed_attachments,
                                            uint32_t gpu_generation)
{
    struct fixture *f = calloc(1, sizeof(*f));
    struct ntasi_agx_submission_memory_options options;
    uint64_t global_dva = UINT64_C(0x100000000);
    uint64_t vm_dva = UINT64_C(0x200000000);

    check(f != NULL, "allocate fixture");
    f->global = calloc(NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS,
                       sizeof(*f->global));
    f->vm = calloc(NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS,
                   sizeof(*f->vm));
    f->bindings = calloc(1, sizeof(*f->bindings));
    f->result = calloc(1, sizeof(*f->result));
    check(f->global != NULL && f->vm != NULL && f->bindings != NULL &&
              f->result != NULL,
          "allocate fixture arrays");
    for (uint32_t i = 0; i < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; i++)
        f->scene_slot[i] = UINT32_MAX;

    if (parsed_attachments) {
        struct stream_builder builder = {0};
        struct ntasi_kmd_uapi_attachment vertex_attachment = {
            .pointer = UINT64_C(0x720000000),
            .size = 0x180,
        };
        struct ntasi_kmd_uapi_attachment fragment_attachment = {
            .pointer = UINT64_C(0x730000000),
            .size = 0x4000,
        };
        struct ntasi_kmd_uapi_cmd_render render = valid_render();
        struct ntasi_kmd_uapi_cmd_compute compute = valid_compute();

        stream_append(&builder, NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS,
                      NTASI_KMD_UAPI_BARRIER_NONE, &vertex_attachment,
                      (uint16_t)sizeof(vertex_attachment));
        stream_append(&builder, NTASI_KMD_UAPI_SET_FRAGMENT_ATTACHMENTS,
                      NTASI_KMD_UAPI_BARRIER_NONE, &fragment_attachment,
                      (uint16_t)sizeof(fragment_attachment));
        stream_append(&builder, NTASI_KMD_UAPI_CMD_RENDER,
                      NTASI_KMD_UAPI_BARRIER_NONE, &render,
                      (uint16_t)sizeof(render));
        stream_append(&builder, NTASI_KMD_UAPI_CMD_COMPUTE, 1u, &compute,
                      (uint16_t)sizeof(compute));
        check(ntasi_agx_submit_plan_build(
                  builder.data, builder.size, false, false, &f->submit) ==
                  NTASI_AGX_SUBMIT_PLAN_OK,
              "parse materialization plan with vertex/fragment attachments");
    } else {
        f->submit.hardware_command_count = 2;
        f->submit.commands[0].cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
        f->submit.commands[0].payload.render = valid_render();
        f->submit.commands[1].cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
        f->submit.commands[1].payload.compute = valid_compute();
        f->submit.commands[1].explicit_barrier_mask = 1;
        f->submit.commands[1].explicit_barrier_index[0] = 1;
        f->submit.commands[1].explicit_barrier_index[1] =
            NTASI_KMD_UAPI_BARRIER_NONE;
        f->submit.command_count[0] = 1;
        f->submit.command_count[1] = 2;
        f->submit.command_count[2] = 2;
        f->submit.event_count[0] = 1;
        f->submit.event_count[1] = 1;
        f->submit.event_count[2] = 1;
    }

    memset(&options, 0, sizeof(options));
    options.gpu_generation = gpu_generation;
    options.measured_clusters = 2;
    options.init_buffer_mask = 1;
    check(ntasi_agx_submission_memory_plan_build(
              &f->submit, &options, &f->memory) ==
              NTASI_AGX_SUBMISSION_MEMORY_OK,
          "build mixed allocation plan");
    for (uint32_t i = 0; i < f->memory.global_count; i++) {
        const struct ntasi_agx_submission_global_spec *spec =
            &f->memory.global[i];

        allocation_init(&f->global[i], global_dva, spec->size,
                        spec->alignment, spec->role, spec->command_index,
                        spec->heap_class,
                        NTASI_AGX_MEMORY_LIFETIME_SUBMISSION);
        global_dva = f->global[i].dva + f->global[i].reserved_size + 0x10000;
    }
    for (uint32_t i = 0; i < f->memory.vm_count; i++) {
        const struct ntasi_agx_submission_vm_spec *spec = &f->memory.vm[i];
        struct ntasi_agx_submission_indexed_binding *indexed;

        if (spec->lifetime != NTASI_AGX_MEMORY_LIFETIME_SUBMISSION)
            continue;
        indexed = &f->vm[f->vm_count++];
        indexed->plan_index = (uint16_t)i;
        allocation_init(&indexed->binding, vm_dva, spec->size,
                        spec->alignment, spec->role, spec->command_index,
                        spec->memory_class, spec->lifetime);
        vm_dva = indexed->binding.dva + indexed->binding.reserved_size +
                 0x10000;
    }
    allocation_init(&f->tpc, UINT64_C(0x300000000),
                    f->memory.final_tpc_size, NTASI_AGX_VM_MIN_ALIGNMENT,
                    NTASI_AGX_MEMORY_TPC, 0,
                    NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW,
                    NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER);
    {
        int brc = ntasi_agx_submission_binding_set_build(
            &f->memory, f->global, f->memory.global_count, f->vm,
            f->vm_count, &f->tpc, f->bindings);

        if (brc != NTASI_AGX_SUBMISSION_BINDINGS_OK)
            printf("binding rc=%d global=%u/%u vm=%u gen=%u tpc=%llu final=%llu\n",
                   brc, f->memory.global_count, f->bindings->global_count,
                   f->vm_count, f->memory.gpu_generation,
                   (unsigned long long)f->tpc.size,
                   (unsigned long long)f->memory.final_tpc_size);
        check(brc == NTASI_AGX_SUBMISSION_BINDINGS_OK,
              "build mixed binding set");
    }

    f->reservation.token = 9;
    f->reservation.queue_id = 7;
    f->reservation.pipe_mask = 7;
    f->reservation.event_slot[0] = 3;
    f->reservation.event_slot[1] = 4;
    f->reservation.event_slot[2] = 5;
    f->reservation.command_count[0] = 2; /* InitBuffer + vertex */
    f->reservation.command_count[1] = 2; /* internal barrier + fragment */
    f->reservation.command_count[2] = 2; /* explicit barrier + compute */
    for (uint32_t pipe = 0; pipe < 3; pipe++) {
        f->reservation.event_count[pipe] = 1;
        f->reservation.start_stamp[pipe] =
            ntasi_agx_stamp_init(f->reservation.event_slot[pipe]);
        f->reservation.target_stamp[pipe] =
            ntasi_agx_stamp_next(f->reservation.start_stamp[pipe]);
        f->reservation.start_event_seq[pipe] = 10u + pipe;
    }

    f->resources.queue_id = 7;
    f->resources.gpu_generation = gpu_generation;
    f->resources.core_mask[0] = 0x1ffu;
    f->resources.core_mask[1] = 0x1ffu;
    f->resources.firmware_queue_id = 0x1234u;
    f->resources.vm_slot = 6;
    f->resources.counter_base = 100;
    f->resources.notifier_dva = UINT64_C(0x500000000);
    f->resources.queue_info_dva[0] = UINT64_C(0x500010000);
    f->resources.queue_info_dva[1] = UINT64_C(0x500020000);
    f->resources.queue_info_dva[2] = UINT64_C(0x500030000);
    f->resources.stats_dva[0] = UINT64_C(0x500040004);
    f->resources.stats_dva[1] = UINT64_C(0x500050008);
    f->resources.stats_dva[2] = UINT64_C(0x500060000);
    f->resources.buffer_info_dva = UINT64_C(0x500070000);
    f->resources.buffer_kernel_dva = UINT64_C(0x500080000);
    f->resources.buffer_stats_dva = UINT64_C(0x500090000);
    f->resources.usc_exec_base = UINT64_C(0x5000a0000);
    f->resources.tvb_block_count = 16;
    f->resources.events.driver_stamps_dva = UINT64_C(0x5000b0000);
    f->resources.events.firmware_stamps_dva = UINT64_C(0x5000c0000);
    f->scene_slot[0] = 7;
    return f;
}

static struct fixture *fixture_new(void)
{
    return fixture_new_internal(false, NTASI_AGX_GPU_GENERATION_DEFAULT);
}

static struct fixture *fixture_new_generation(uint32_t gpu_generation)
{
    return fixture_new_internal(false, gpu_generation);
}

static void fixture_free(struct fixture *f)
{
    if (f == NULL)
        return;
    for (uint32_t i = 0; i < f->memory.global_count; i++)
        free((void *)f->global[i].cpu_address);
    for (uint32_t i = 0; i < f->vm_count; i++)
        free((void *)f->vm[i].binding.cpu_address);
    free((void *)f->tpc.cpu_address);
    free(f->global);
    free(f->vm);
    free(f->bindings);
    free(f->result);
    free(f);
}

static struct ntasi_agx_submission_binding binding(
    const struct fixture *f, uint32_t command, uint16_t role)
{
    struct ntasi_agx_submission_binding result;

    check(ntasi_agx_submission_binding_find(
              f->bindings, (uint16_t)command, role, &result) ==
              NTASI_AGX_SUBMISSION_BINDINGS_OK,
          "find fixture binding");
    return result;
}

static void test_mixed_materialization(void)
{
    struct fixture *f = fixture_new();
    struct ntasi_agx_submission_binding scene =
        binding(f, 0, NTASI_AGX_MEMORY_SCENE);
    struct ntasi_agx_submission_binding control =
        binding(f, 0, NTASI_AGX_MEMORY_CONTROL_WORD);
    struct ntasi_agx_submission_binding user =
        binding(f, 0, NTASI_AGX_MEMORY_USER_BUFFER);
    struct ntasi_agx_submission_binding internal =
        binding(f, 0, NTASI_AGX_MEMORY_RENDER_INTERNAL_BARRIER);
    struct ntasi_agx_submission_binding explicit =
        binding(f, 1, NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER);
    struct ntasi_agx_submission_binding init =
        binding(f, 0, NTASI_AGX_MEMORY_INIT_BUFFER);
    struct ntasi_agx_submission_binding vertex =
        binding(f, 0, NTASI_AGX_MEMORY_VERTEX_WORK);
    struct ntasi_agx_submission_binding vertex_micro =
        binding(f, 0, NTASI_AGX_MEMORY_VERTEX_MICROSEQ);
    struct ntasi_agx_submission_binding fragment =
        binding(f, 0, NTASI_AGX_MEMORY_FRAGMENT_WORK);
    struct ntasi_agx_submission_binding fragment_micro =
        binding(f, 0, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ);
    struct ntasi_agx_submission_binding compute =
        binding(f, 1, NTASI_AGX_MEMORY_COMPUTE_WORK);
    const uint8_t *scene_raw;
    const uint8_t *explicit_raw;

    memset((void *)f->tpc.cpu_address, 0x5a, (size_t)f->tpc.size);
    check(ntasi_agx_submission_materialize(
              &f->submit, &f->memory, f->bindings, &f->reservation,
              &f->resources, f->timestamps, f->scene_slot, f->result) ==
              NTASI_AGX_SUBMISSION_MATERIALIZE_OK,
          "materialize mixed render/barrier/compute submission");
    check(f->result->ring_count[0] == 2 &&
              f->result->ring_dva[0][0] == init.dva &&
              f->result->ring_dva[0][1] == vertex.dva,
          "vertex ring order is InitBuffer then RunVertex");
    check(f->result->ring_count[1] == 2 &&
              f->result->ring_dva[1][0] == internal.dva &&
              f->result->ring_dva[1][1] == fragment.dva,
          "fragment ring order is internal barrier then RunFragment");
    check(f->result->ring_count[2] == 2 &&
              f->result->ring_dva[2][0] == explicit.dva &&
              f->result->ring_dva[2][1] == compute.dva,
          "compute ring order preserves explicit render dependency");
    check(f->result->counter_end == 103 &&
              f->result->commands[0].stamp[0] ==
                  ntasi_agx_stamp_next(ntasi_agx_stamp_init(3)) &&
              f->result->commands[0].stamp[1] ==
                  ntasi_agx_stamp_next(ntasi_agx_stamp_init(4)) &&
              f->result->commands[1].event_seq[0] == 12,
          "source-pinned counters, stamps, and event sequences");
    check(f->result->render_count == 1u,
          "materializer carries exactly one TVB increment per render");
    check(get_u32le((const uint8_t *)vertex_micro.cpu_address + 0x44u) ==
                  f->resources.firmware_queue_id &&
              get_u32le((const uint8_t *)fragment_micro.cpu_address + 0x5cu) ==
                  f->resources.firmware_queue_id &&
              ((const uint8_t *)vertex.cpu_address)
                      [NTASI_AGX_G14X_VTX_CLIENT_SEQUENCE] ==
                  (uint8_t)f->resources.firmware_queue_id &&
              ((const uint8_t *)fragment.cpu_address)
                      [NTASI_AGX_G14X_FRG_CLIENT_SEQUENCE] ==
                  (uint8_t)f->resources.firmware_queue_id &&
              f->reservation.queue_id != f->resources.firmware_queue_id,
          "firmware queue identity is distinct from recyclable logical id");
    check(get_u64le((const uint8_t *)vertex_micro.cpu_address + 0x2cu) ==
                  f->resources.stats_dva[0] &&
              get_u64le((const uint8_t *)vertex_micro.cpu_address + 0x1acu) ==
                  f->resources.stats_dva[0] &&
              get_u64le((const uint8_t *)fragment_micro.cpu_address + 0x24u) ==
                  f->resources.stats_dva[1] &&
              get_u64le((const uint8_t *)fragment_micro.cpu_address + 0x1ecu) ==
                  f->resources.stats_dva[1],
          "Start/Finalize use embedded vertex+4 and fragment+8 statistics payloads");

    scene_raw = (const uint8_t *)scene.cpu_address;
    check(get_u64le(scene_raw + 0x00) == control.dva &&
              get_u64le(scene_raw + 0x08) == control.dva &&
              get_u64le(scene_raw + 0x28) == user.dva &&
              get_u64le(scene_raw + 0x3c) ==
                  f->resources.buffer_stats_dva &&
              get_u32le(scene_raw + 0x44) == 0,
          "exact G14X Scene control/user/stats pointers");
    explicit_raw = (const uint8_t *)explicit.cpu_address;
    check(get_u32le(explicit_raw) == 4 &&
              get_u64le(explicit_raw + 4) ==
                  f->resources.events.firmware_stamps_dva + 4u * 4u &&
              get_u32le(explicit_raw + 0xc) ==
                  ntasi_agx_stamp_next(ntasi_agx_stamp_init(4)) &&
              get_u32le(explicit_raw + 0x14) ==
                  ntasi_agx_stamp_next(ntasi_agx_stamp_init(5)) &&
              get_u32le(explicit_raw + 0x18) == 0xffffbbbb,
          "explicit barrier waits on render fragment and stamps compute");
    check(((const uint8_t *)f->tpc.cpu_address)[0] == 0x5a,
          "materializer never clears retained queue TPC generation");
    fixture_free(f);
}


static void test_g13_materialization(void)
{
    struct fixture *f = fixture_new_generation(NTASI_AGX_GPU_GENERATION_G13);
    struct ntasi_agx_submission_binding scene =
        binding(f, 0, NTASI_AGX_MEMORY_SCENE);
    struct ntasi_agx_submission_binding user =
        binding(f, 0, NTASI_AGX_MEMORY_USER_BUFFER);
    struct ntasi_agx_submission_binding internal =
        binding(f, 0, NTASI_AGX_MEMORY_RENDER_INTERNAL_BARRIER);
    struct ntasi_agx_submission_binding vertex =
        binding(f, 0, NTASI_AGX_MEMORY_VERTEX_WORK);
    struct ntasi_agx_submission_binding vertex_micro =
        binding(f, 0, NTASI_AGX_MEMORY_VERTEX_MICROSEQ);
    struct ntasi_agx_submission_binding fragment =
        binding(f, 0, NTASI_AGX_MEMORY_FRAGMENT_WORK);
    struct ntasi_agx_submission_binding fragment_micro =
        binding(f, 0, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ);
    struct ntasi_agx_submission_binding compute =
        binding(f, 1, NTASI_AGX_MEMORY_COMPUTE_WORK);
    struct ntasi_agx_submission_binding compute_micro =
        binding(f, 1, NTASI_AGX_MEMORY_COMPUTE_MICROSEQ);
    const uint8_t *scene_raw;
    const uint8_t *barrier_raw;
    struct ntasi_agx_submission_binding absent;

    check(ntasi_agx_submission_binding_find(
              f->bindings, 0, NTASI_AGX_MEMORY_CONTROL_WORD, &absent) !=
              NTASI_AGX_SUBMISSION_BINDINGS_OK,
          "G13 binding set has no Scene control word");
    {
        struct ntasi_agx_submission_materialize_diag mdiag = {0};
        int mrc = ntasi_agx_submission_materialize_ex(
            &f->submit, &f->memory, f->bindings, &f->reservation,
            &f->resources, f->timestamps, f->scene_slot, f->result, &mdiag);

        if (mrc != NTASI_AGX_SUBMISSION_MATERIALIZE_OK)
            printf("materialize rc=%d site=%u pipe=%u expected=%u actual=%u\n",
                   mrc, mdiag.site, mdiag.pipe, mdiag.expected, mdiag.actual);
        check(mrc == NTASI_AGX_SUBMISSION_MATERIALIZE_OK,
              "materialize the G13 render/barrier/compute submission");
    }
    check(f->result->ring_count[0] == 2 &&
              f->result->ring_count[1] == 2 &&
              f->result->ring_count[2] == 2 &&
              f->result->ring_dva[0][1] == vertex.dva &&
              f->result->ring_dva[1][1] == fragment.dva &&
              f->result->ring_dva[2][1] == compute.dva,
          "G13 ring order matches G14X");

    scene_raw = (const uint8_t *)scene.cpu_address;
    check(get_u64le(scene_raw + 0x18) == user.dva &&
              get_u64le(scene_raw + 0x2c) ==
                  f->resources.buffer_stats_dva &&
              all_zero(scene_raw, 0x18) &&
              all_zero(scene_raw + 0x34, 0x48u - 0x34u),
          "G13 Scene writes user_buffer at 0x18 and stats at 0x2c");

    barrier_raw = (const uint8_t *)internal.cpu_address;
    check(get_u32le(barrier_raw) == 4 &&
              get_u32le(barrier_raw + 0x20) == 0,
          "G13 internal barrier is the 0x40-byte record");

    check(get_u32le((const uint8_t *)vertex.cpu_address) == 0 &&
              get_u64le((const uint8_t *)vertex.cpu_address +
                        NTASI_AGX_G13_VTX_JOB_PARAMS1 + 0x20) != 0 &&
              get_u32le((const uint8_t *)vertex.cpu_address +
                        NTASI_AGX_G13_VTX_JOB_PARAMS1 + 0xa8) == 0xa540,
          "G13 vertex work carries JobParameters1, not RegisterArray");
    check(get_u64le((const uint8_t *)vertex_micro.cpu_address + 0x04) ==
                  vertex.dva + NTASI_AGX_G13_VTX_TILING_PARAMS &&
              get_u32le((const uint8_t *)vertex_micro.cpu_address + 0x18c) ==
                  0x101 &&
              get_u32le((const uint8_t *)fragment_micro.cpu_address + 0x1ac) ==
                  0x10001 &&
              get_u32le((const uint8_t *)compute_micro.cpu_address + 0x16c) ==
                  0x800001,
          "G13 microsequences use WaitForIdle, not WaitForIdle2");
    check(get_u32le((const uint8_t *)compute.cpu_address) == 3 &&
              get_u64le((const uint8_t *)compute.cpu_address +
                        NTASI_AGX_G13_CP_JOB_PARAMS1) != 0 &&
              get_u64le((const uint8_t *)compute.cpu_address +
                        NTASI_AGX_G13_CP_JOB_PARAMS1 + 8) ==
                  f->submit.commands[1].payload.compute.cdm_ctrl_stream_base &&
              get_u32le((const uint8_t *)compute.cpu_address +
                        NTASI_AGX_G13_CP_MICROSEQUENCE + 8) ==
                  NTASI_AGX_G13_COMPUTE_MICROSEQ_SIZE &&
              get_u32le((const uint8_t *)fragment.cpu_address) == 1 &&
              get_u32le((const uint8_t *)fragment.cpu_address +
                        NTASI_AGX_G13_FRG_MICROSEQUENCE + 8) ==
                  NTASI_AGX_G13_FRAGMENT_MICROSEQ_SIZE,
          "G13 materializer selects the G13 compute/vertex/fragment sizes");
    fixture_free(f);
}

static void test_materialization_profile(void)
{
    struct fixture *f = fixture_new();
    struct ntasi_agx_submission_materialize_diag diag = {0};
    uint64_t expected_global_bytes = 0u;
    uint64_t expected_vm_bytes = 0u;
    uint64_t tick = 0u;

    for (uint32_t i = 0u; i < f->bindings->global_count; i++) {
        const struct ntasi_agx_submission_binding *binding =
            &f->bindings->global[i];

        if (binding->role == NTASI_AGX_MEMORY_COMPUTE_TIMESTAMPS ||
            binding->role == NTASI_AGX_MEMORY_RENDER_TIMESTAMPS ||
            binding->role == NTASI_AGX_MEMORY_CONTROL_WORD)
            expected_global_bytes += binding->size;
    }
    for (uint32_t i = 0u; i < f->bindings->vm_count; i++)
        expected_vm_bytes += f->bindings->vm[i].binding.size;
    diag.read_clock = test_clock;
    diag.clock_context = &tick;
    check(ntasi_agx_submission_materialize_ex(
              &f->submit, &f->memory, f->bindings, &f->reservation,
              &f->resources, f->timestamps, f->scene_slot, f->result,
              &diag) == NTASI_AGX_SUBMISSION_MATERIALIZE_OK,
          "profiled materialization succeeds");
    check(diag.validate_ticks == 1u && diag.dry_run_ticks == 1u &&
              diag.global_clear_ticks == 1u && diag.vm_clear_ticks == 1u &&
              diag.write_run_ticks == 1u,
          "profile clock splits every deterministic materializer pass");
    check(diag.global_clear_bytes == expected_global_bytes &&
              diag.vm_clear_bytes == expected_vm_bytes,
          "profile counts exact cleared global and VM binding bytes");
    fixture_free(f);
}

static void test_reused_backing_matches_fresh_backing(void)
{
    struct fixture *fresh = fixture_new();
    struct fixture *reused = fixture_new();

    for (uint32_t i = 0u; i < reused->bindings->global_count; i++) {
        memset((void *)reused->bindings->global[i].cpu_address, 0xa5,
               (size_t)reused->bindings->global[i].size);
    }
    for (uint32_t i = 0u; i < reused->bindings->vm_count; i++) {
        memset((void *)reused->bindings->vm[i].binding.cpu_address, 0x5a,
               (size_t)reused->bindings->vm[i].binding.size);
    }
    memset((void *)fresh->tpc.cpu_address, 0x3c, (size_t)fresh->tpc.size);
    memset((void *)reused->tpc.cpu_address, 0x3c, (size_t)reused->tpc.size);

    check(ntasi_agx_submission_materialize(
              &fresh->submit, &fresh->memory, fresh->bindings,
              &fresh->reservation, &fresh->resources, fresh->timestamps,
              fresh->scene_slot, fresh->result) ==
              NTASI_AGX_SUBMISSION_MATERIALIZE_OK,
          "fresh backing materializes for reuse comparison");
    check(ntasi_agx_submission_materialize(
              &reused->submit, &reused->memory, reused->bindings,
              &reused->reservation, &reused->resources, reused->timestamps,
              reused->scene_slot, reused->result) ==
              NTASI_AGX_SUBMISSION_MATERIALIZE_OK,
          "nonzero recycled backing materializes");
    check(memcmp(fresh->result, reused->result, sizeof(*fresh->result)) == 0,
          "recycled backing produces the fresh materialized result");
    for (uint32_t i = 0u; i < fresh->bindings->global_count; i++) {
        check(fresh->bindings->global[i].size ==
                  reused->bindings->global[i].size &&
                  memcmp((const void *)fresh->bindings->global[i].cpu_address,
                         (const void *)reused->bindings->global[i].cpu_address,
                         (size_t)fresh->bindings->global[i].size) == 0,
              "every recycled global record matches fresh bytes");
    }
    for (uint32_t i = 0u; i < fresh->bindings->vm_count; i++) {
        check(fresh->bindings->vm[i].binding.size ==
                  reused->bindings->vm[i].binding.size &&
                  memcmp((const void *)fresh->bindings->vm[i].binding.cpu_address,
                         (const void *)reused->bindings->vm[i].binding.cpu_address,
                         (size_t)fresh->bindings->vm[i].binding.size) == 0,
              "every recycled VM scratch object matches fresh zero bytes");
    }
    check(memcmp((const void *)fresh->tpc.cpu_address,
                 (const void *)reused->tpc.cpu_address,
                 (size_t)fresh->tpc.size) == 0 &&
              ((const uint8_t *)fresh->tpc.cpu_address)[0] == 0x3c,
          "retained TPC bytes remain outside submission initialization");

    fixture_free(reused);
    fixture_free(fresh);
}

static void test_fragment_attachment_suppression(void)
{
    struct fixture *normal = fixture_new_internal(
        true, NTASI_AGX_GPU_GENERATION_DEFAULT);
    struct fixture *suppressed = fixture_new_internal(
        true, NTASI_AGX_GPU_GENERATION_DEFAULT);
    struct ntasi_agx_submit_plan normal_plan = normal->submit;
    struct ntasi_agx_submit_plan suppressed_plan = suppressed->submit;
    struct ntasi_agx_submission_binding normal_vertex_micro =
        binding(normal, 0, NTASI_AGX_MEMORY_VERTEX_MICROSEQ);
    struct ntasi_agx_submission_binding suppressed_vertex_micro =
        binding(suppressed, 0, NTASI_AGX_MEMORY_VERTEX_MICROSEQ);
    struct ntasi_agx_submission_binding normal_fragment_work =
        binding(normal, 0, NTASI_AGX_MEMORY_FRAGMENT_WORK);
    struct ntasi_agx_submission_binding suppressed_fragment_work =
        binding(suppressed, 0, NTASI_AGX_MEMORY_FRAGMENT_WORK);
    struct ntasi_agx_submission_binding normal_fragment_micro =
        binding(normal, 0, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ);
    struct ntasi_agx_submission_binding suppressed_fragment_micro =
        binding(suppressed, 0, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ);
    const uint8_t *normal_vertex =
        (const uint8_t *)normal_vertex_micro.cpu_address;
    const uint8_t *suppressed_vertex =
        (const uint8_t *)suppressed_vertex_micro.cpu_address;
    const uint8_t *normal_fragment =
        (const uint8_t *)normal_fragment_micro.cpu_address;
    const uint8_t *suppressed_fragment =
        (const uint8_t *)suppressed_fragment_micro.cpu_address;
    uint8_t *expected_suppressed;

    check(normal->submit.commands[0].attachments[0].count == 1u &&
              normal->submit.commands[0].attachments[0].items[0].address ==
                  UINT64_C(0x720000000) &&
              normal->submit.commands[0].attachments[1].count == 1u &&
              normal->submit.commands[0].attachments[1].items[0].address ==
                  UINT64_C(0x730000000) &&
              normal->submit.commands[0].attachments[1].items[0].cache_lines ==
                  0x80u,
          "parser retains one nonzero vertex and fragment attachment");
    suppressed->resources.suppress_fragment_attachments = 1u;
    check(ntasi_agx_submission_materialize(
              &normal->submit, &normal->memory, normal->bindings,
              &normal->reservation, &normal->resources, normal->timestamps,
              normal->scene_slot, normal->result) ==
              NTASI_AGX_SUBMISSION_MATERIALIZE_OK &&
              ntasi_agx_submission_materialize(
                  &suppressed->submit, &suppressed->memory,
                  suppressed->bindings, &suppressed->reservation,
                  &suppressed->resources, suppressed->timestamps,
                  suppressed->scene_slot, suppressed->result) ==
                  NTASI_AGX_SUBMISSION_MATERIALIZE_OK,
          "materialize normal and WDDM-suppressed attachment variants");

    check(get_u64le(normal_fragment + 0x9c) == UINT64_C(0x730000000) &&
              get_u32le(normal_fragment + 0xa4) == 0x80u &&
              get_u32le(normal_fragment + 0x19c) == 1u &&
              get_u32le(normal_fragment + 0x258) == 1u,
          "normal fragment Start/Finalize serializes attachment and count");
    check(get_u64le(suppressed_fragment + 0x9c) == 0u &&
              get_u64le(suppressed_fragment + 0xa4) == 0u &&
              get_u32le(suppressed_fragment + 0x19c) == 0u &&
              get_u32le(suppressed_fragment + 0x258) == 0u,
          "suppression zeros fragment attachment, count, and Finalize marker");
    check(memcmp(&normal_plan, &normal->submit, sizeof(normal_plan)) == 0 &&
              memcmp(&suppressed_plan, &suppressed->submit,
                     sizeof(suppressed_plan)) == 0 &&
              memcmp(&normal->submit, &suppressed->submit,
                     sizeof(normal->submit)) == 0,
          "suppression does not mutate either parsed submit plan");
    check(memcmp(normal->result, suppressed->result,
                 sizeof(*normal->result)) == 0,
          "suppression preserves every ring entry, stamp, event, and counter");
    check(get_u64le(normal_vertex + 0x78) == UINT64_C(0x720000000) &&
              get_u32le(normal_vertex + 0x178) == 1u &&
              get_u32le(normal_vertex + 0x208) == 1u &&
              normal_vertex_micro.size == suppressed_vertex_micro.size &&
              memcmp(normal_vertex, suppressed_vertex,
                     (size_t)normal_vertex_micro.size) == 0,
          "suppression preserves vertex attachment serialization byte-for-byte");
    check(normal_fragment_work.size == suppressed_fragment_work.size &&
              memcmp((const void *)normal_fragment_work.cpu_address,
                     (const void *)suppressed_fragment_work.cpu_address,
                     (size_t)normal_fragment_work.size) == 0,
          "suppression does not alter fragment WorkCommand bytes");

    check(normal_fragment_micro.size == suppressed_fragment_micro.size,
          "fragment microsequence allocation sizes match");
    expected_suppressed = malloc((size_t)normal_fragment_micro.size);
    check(expected_suppressed != NULL,
          "allocate expected suppressed fragment microsequence");
    memcpy(expected_suppressed, normal_fragment,
           (size_t)normal_fragment_micro.size);
    memset(expected_suppressed + 0x9c, 0, 16u);
    memset(expected_suppressed + 0x19c, 0, 4u);
    memset(expected_suppressed + 0x258, 0, 4u);
    check(memcmp(expected_suppressed, suppressed_fragment,
                 (size_t)normal_fragment_micro.size) == 0,
          "suppression changes only fragment attachment payload/count/Finalize");
    free(expected_suppressed);
    fixture_free(normal);
    fixture_free(suppressed);
}

static void test_preflight_atomicity(void)
{
    struct fixture *f = fixture_new();
    unsigned char snapshot[sizeof(*f->result)];
    uint8_t *first = (uint8_t *)f->global[0].cpu_address;

    memset(first, 0xa5, (size_t)f->global[0].size);
    memset(f->result, 0x6b, sizeof(*f->result));
    memcpy(snapshot, f->result, sizeof(snapshot));
    f->submit.commands[1].payload.compute.cdm_ctrl_stream_end =
        f->submit.commands[1].payload.compute.cdm_ctrl_stream_base;
    check(ntasi_agx_submission_materialize(
              &f->submit, &f->memory, f->bindings, &f->reservation,
              &f->resources, f->timestamps, f->scene_slot, f->result) ==
              NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_SERIALIZER,
          "reject invalid late compute stream in preflight");
    check(first[0] == 0xa5 &&
              memcmp(snapshot, f->result, sizeof(snapshot)) == 0,
          "failed second-command preflight mutates no binding or output");
    f->submit.commands[1].payload.compute.cdm_ctrl_stream_end =
        f->submit.commands[1].payload.compute.cdm_ctrl_stream_base + 0x100u;
    f->resources.firmware_queue_id = 0u;
    check(ntasi_agx_submission_materialize(
              &f->submit, &f->memory, f->bindings, &f->reservation,
              &f->resources, f->timestamps, f->scene_slot, f->result) ==
              NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_ARGUMENT,
          "reserved firmware queue identity fails before serialization");
    check(first[0] == 0xa5 &&
              memcmp(snapshot, f->result, sizeof(snapshot)) == 0,
          "firmware identity rejection mutates no binding or output");
    fixture_free(f);
}

static void test_index_zero_prior_event(void)
{
    struct fixture *f = fixture_new();
    struct ntasi_agx_submission_binding explicit =
        binding(f, 1, NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER);
    const uint8_t *raw;

    f->submit.commands[1].explicit_barrier_index[0] = 0;
    f->reservation.prior_event_valid[0] = true;
    f->reservation.prior_event_slot[0] = 9;
    f->reservation.prior_event_stamp[0] = 0x09005500;
    check(ntasi_agx_submission_materialize(
              &f->submit, &f->memory, f->bindings, &f->reservation,
              &f->resources, f->timestamps, f->scene_slot, f->result) ==
              NTASI_AGX_SUBMISSION_MATERIALIZE_OK,
          "materialize barrier index zero from prior render event");
    raw = (const uint8_t *)explicit.cpu_address;
    check(get_u64le(raw + 4) ==
              f->resources.events.firmware_stamps_dva + 9u * 4u &&
              get_u32le(raw + 0xc) == 0x09005500,
          "index-zero barrier uses snapshotted prior slot and stamp");
    fixture_free(f);
}

static void test_tvb_growth_is_fail_closed(void)
{
    struct fixture *f = fixture_new();

    f->resources.tvb_block_count =
        NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
    check(f->memory.commands[0].tile_info.min_tvb_blocks == 16 &&
              ntasi_agx_submission_materialize(
                  &f->submit, &f->memory, f->bindings, &f->reservation,
                  &f->resources, f->timestamps, f->scene_slot, f->result) ==
                  NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE,
          "reject render until queue TVB backing reaches scene minimum");
    fixture_free(f);
}

static void test_stats_payload_alignment(void)
{
    struct fixture *f = fixture_new();

    f->resources.stats_dva[0] += 2u;
    check(ntasi_agx_submission_materialize(
              &f->submit, &f->memory, f->bindings, &f->reservation,
              &f->resources, f->timestamps, f->scene_slot, f->result) ==
              NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE,
          "reject vertex statistics payload not aligned to four bytes");
    f->resources.stats_dva[0] -= 2u;
    f->resources.stats_dva[1] += 4u;
    check(ntasi_agx_submission_materialize(
              &f->submit, &f->memory, f->bindings, &f->reservation,
              &f->resources, f->timestamps, f->scene_slot, f->result) ==
              NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE,
          "reject fragment statistics payload not aligned to eight bytes");
    fixture_free(f);
}

int main(void)
{
    test_mixed_materialization();
    test_g13_materialization();
    test_materialization_profile();
    test_reused_backing_matches_fresh_backing();
    test_fragment_attachment_suppression();
    test_index_zero_prior_event();
    test_tvb_growth_is_fail_closed();
    test_stats_payload_alignment();
    test_preflight_atomicity();
    printf("agx-submission-materialize: exact composite serializer passed\n");
    return 0;
}
