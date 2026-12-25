/* SPDX-License-Identifier: MIT */
#include "agxkmd_dispatch.h"
#include "agxkmd_objtable.h"
#include "agxkmd_t6020_params.h"
#include "agxkmd_validate.h"

/* Only for NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS in test_validate_syncobj_and_gem_ext()
 * below -- agxkmd_validate.c depends on this seam too (see its own comment),
 * but agxkmd_validate.h deliberately does not re-export it. */
#include "../../cores/kmd-syncobj-core/kmd_syncobj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("agxkmd-portable: FAIL: %s\n", what);
        exit(1);
    }
}

/* ===================== agxkmd_objtable ===================== */

static void test_objtable_vm(void)
{
    struct agxkmd_objtable t;
    agxkmd_objtable_init(&t);

    uint32_t vm_id = 0;
    int rc = agxkmd_vm_create(&t, 0x4000, 0x8000, &vm_id);
    check(rc == AGXKMD_OK, "vm_create ok");
    check(vm_id == 1, "vm_create first id == 1");

    struct agxkmd_vm vm;
    check(agxkmd_vm_lookup(&t, vm_id, &vm) == AGXKMD_OK, "vm_lookup found");
    check(vm.kernel_start == 0x4000 && vm.kernel_end == 0x8000, "vm_lookup fields");
    check(vm.bo_count == 0 && vm.queue_count == 0, "vm starts empty");

    check(agxkmd_vm_lookup(&t, 2, &vm) == AGXKMD_ERR_NOT_FOUND, "vm_lookup unknown but in-range id");
    check(agxkmd_vm_lookup(&t, 999, &vm) == AGXKMD_ERR_ARGUMENT, "vm_lookup out-of-range id");
    check(agxkmd_vm_create(&t, 0, 0, &vm_id) == AGXKMD_ERR_ARGUMENT, "vm_create start>=end rejected");
    check(agxkmd_vm_create(&t, 1, 0x8000, &vm_id) == AGXKMD_ERR_ARGUMENT,
          "vm_create unaligned start rejected");
    check(agxkmd_vm_create(&t, 0, 0x4000, NULL) == AGXKMD_ERR_ARGUMENT, "vm_create null out rejected");

    check(agxkmd_vm_destroy(&t, vm_id) == AGXKMD_OK, "vm_destroy ok");
    check(agxkmd_vm_lookup(&t, vm_id, &vm) == AGXKMD_ERR_NOT_FOUND, "vm gone after destroy");
    check(agxkmd_vm_destroy(&t, vm_id) == AGXKMD_ERR_NOT_FOUND, "double destroy rejected");
}

static void test_objtable_vm_exhaustion(void)
{
    struct agxkmd_objtable t;
    agxkmd_objtable_init(&t);

    uint32_t vm_id = 0;
    for (uint32_t i = 0; i < AGXKMD_MAX_VMS; i++) {
        int rc = agxkmd_vm_create(&t, 0, NTASI_AGX_UAT_PAGE_SIZE, &vm_id);
        check(rc == AGXKMD_OK, "vm_create within capacity");
        check(vm_id == i + 1, "vm ids assigned densely");
    }
    check(agxkmd_vm_create(&t, 0, NTASI_AGX_UAT_PAGE_SIZE, &vm_id) == AGXKMD_ERR_NO_SPACE,
          "vm table exhaustion reported");
    /* AGXKMD_MAX_VMS mirrors agx-uat-core's 63 usable ASID slots (64 minus
     * the kernel context) -- pin the exact number so a change to either
     * seam's geometry is caught here too. */
    check(AGXKMD_MAX_VMS == 63u, "AGXKMD_MAX_VMS == 63 (NTASI_AGX_UAT_NUM_CONTEXTS - 1)");
}

static void test_objtable_bo(void)
{
    struct agxkmd_objtable t;
    agxkmd_objtable_init(&t);

    uint32_t vm_id = 0;
    check(agxkmd_vm_create(&t, 0, NTASI_AGX_UAT_PAGE_SIZE, &vm_id) == AGXKMD_OK, "vm for bo test");

    uint32_t h_shared = 0;
    check(agxkmd_bo_create(&t, 0x1000, 0 /* no flags: shared */, 0, &h_shared) == AGXKMD_OK,
          "bo_create shared ok");

    struct agxkmd_bo bo;
    check(agxkmd_bo_lookup(&t, h_shared, &bo) == AGXKMD_OK, "bo_lookup shared found");
    check(bo.vm_id == 0, "shared bo has vm_id 0 regardless of caller intent");

    /* VM_PRIVATE (bit 1) with a nonexistent VM is rejected. */
    uint32_t h;
    check(agxkmd_bo_create(&t, 0x1000, 0x2u, 999, &h) == AGXKMD_ERR_NOT_FOUND,
          "bo_create vm-private unknown vm rejected");

    /* VM_PRIVATE with a real VM increments that VM's bo_count. */
    uint32_t h_private = 0;
    check(agxkmd_bo_create(&t, 0x2000, 0x2u, vm_id, &h_private) == AGXKMD_OK,
          "bo_create vm-private ok");
    struct agxkmd_vm vm;
    check(agxkmd_vm_lookup(&t, vm_id, &vm) == AGXKMD_OK, "vm_lookup after bo bind");
    check(vm.bo_count == 1, "vm bo_count incremented");

    /* A VM with a live BO cannot be destroyed. */
    check(agxkmd_vm_destroy(&t, vm_id) == AGXKMD_ERR_BUSY, "vm_destroy busy with bo");

    check(agxkmd_bo_set_mapped(&t, h_private, true) == AGXKMD_OK, "bo_set_mapped ok");
    check(agxkmd_bo_lookup(&t, h_private, &bo) == AGXKMD_OK, "bo_lookup after map");
    check(bo.mapped == true, "bo mapped flag set");

    check(agxkmd_bo_close(&t, h_private) == AGXKMD_OK, "bo_close ok");
    check(agxkmd_vm_lookup(&t, vm_id, &vm) == AGXKMD_OK, "vm_lookup after bo close");
    check(vm.bo_count == 0, "vm bo_count decremented");
    check(agxkmd_vm_destroy(&t, vm_id) == AGXKMD_OK, "vm_destroy ok once empty");

    check(agxkmd_bo_create(&t, 0, 0, 0, &h) == AGXKMD_ERR_ARGUMENT, "bo_create zero size rejected");
    check(agxkmd_bo_close(&t, 0) == AGXKMD_ERR_ARGUMENT, "bo_close handle 0 rejected");
    check(agxkmd_bo_close(&t, 500) == AGXKMD_ERR_NOT_FOUND, "bo_close unknown but in-range handle");
    check(agxkmd_bo_close(&t, 999999) == AGXKMD_ERR_ARGUMENT, "bo_close out-of-range handle rejected");
}

static void test_objtable_queue(void)
{
    struct agxkmd_objtable t;
    agxkmd_objtable_init(&t);

    uint32_t vm_id = 0;
    check(agxkmd_vm_create(&t, 0, NTASI_AGX_UAT_PAGE_SIZE, &vm_id) == AGXKMD_OK, "vm for queue test");

    uint32_t q = 0;
    check(agxkmd_queue_create(&t, vm_id, 1 /* MEDIUM */, 0xdead0000, &q) == AGXKMD_OK,
          "queue_create ok");
    check(q == 1, "first queue id == 1");

    struct agxkmd_queue qi;
    check(agxkmd_queue_lookup(&t, q, &qi) == AGXKMD_OK, "queue_lookup found");
    check(qi.vm_id == vm_id && qi.priority == 1 && qi.usc_exec_base == 0xdead0000,
          "queue_lookup fields");

    check(agxkmd_queue_create(&t, vm_id, 9, 0, &q) == AGXKMD_ERR_ARGUMENT,
          "queue_create bad priority rejected");
    check(agxkmd_queue_create(&t, 999, 0, 0, &q) == AGXKMD_ERR_NOT_FOUND,
          "queue_create unknown vm rejected");

    check(agxkmd_vm_destroy(&t, vm_id) == AGXKMD_ERR_BUSY, "vm_destroy busy with queue");

    struct agxkmd_vm vm;
    check(agxkmd_vm_lookup(&t, vm_id, &vm) == AGXKMD_OK, "vm has the queue");
    check(vm.queue_count == 1, "vm queue_count incremented");

    check(agxkmd_queue_destroy(&t, qi.queue_id) == AGXKMD_OK, "queue_destroy ok");
    check(agxkmd_vm_lookup(&t, vm_id, &vm) == AGXKMD_OK, "vm after queue destroy");
    check(vm.queue_count == 0, "vm queue_count decremented");
    check(agxkmd_vm_destroy(&t, vm_id) == AGXKMD_OK, "vm_destroy ok once empty");
}

static void test_objtable_bindings(void)
{
    struct agxkmd_objtable t;
    struct agxkmd_binding binding;
    struct agxkmd_vm vm;
    struct agxkmd_bo bo;
    uint32_t vm_id = 0;
    uint32_t other_vm = 0;
    uint32_t shared = 0;
    uint32_t private_bo = 0;

    agxkmd_objtable_init(&t);
    check(agxkmd_vm_create(&t, 0x20000000ull, 0x24000000ull, &vm_id) == AGXKMD_OK,
          "binding vm create");
    check(agxkmd_vm_create(&t, 0x30000000ull, 0x34000000ull, &other_vm) == AGXKMD_OK,
          "binding second vm create");
    check(agxkmd_bo_create(&t, 0x10000, 0, 0, &shared) == AGXKMD_OK,
          "binding shared bo create");
    check(agxkmd_bo_create(&t, 0x8000, 0x2u, vm_id, &private_bo) == AGXKMD_OK,
          "binding private bo create");

    check(agxkmd_binding_map(&t, vm_id, shared, 0, 0xc000, 0x100000, 0x6u) == AGXKMD_OK,
          "binding map three pages RW");
    check(agxkmd_binding_lookup(&t, vm_id, 0x104000, &binding) == AGXKMD_OK,
          "binding lookup second page");
    check(binding.bo_handle == shared && binding.offset == 0 && binding.range == 0xc000,
          "binding lookup fields");
    check(agxkmd_vm_lookup(&t, vm_id, &vm) == AGXKMD_OK && vm.binding_count == 1,
          "vm binding count increments");
    check(agxkmd_bo_lookup(&t, shared, &bo) == AGXKMD_OK && bo.binding_count == 1,
          "bo binding count increments");
    check(agxkmd_bo_close(&t, shared) == AGXKMD_ERR_BUSY,
          "bound bo cannot close without hardware unmap");
    check(agxkmd_vm_destroy(&t, vm_id) == AGXKMD_ERR_BUSY,
          "vm with mapping cannot be destroyed");

    check(agxkmd_binding_map(&t, vm_id, shared, 0, 0x4000, 0x104000, 0x2u) ==
              AGXKMD_ERR_CONFLICT,
          "overlapping map rejected");
    check(agxkmd_binding_map(&t, vm_id, shared, 0, 0x4000, 0x20000000ull, 0x2u) ==
              AGXKMD_ERR_ARGUMENT,
          "kernel carveout map rejected");
    check(agxkmd_binding_map(&t, vm_id, shared, 0, 0x4000, 0, 0x2u) ==
              AGXKMD_ERR_ARGUMENT,
          "VA below user window rejected");
    check(agxkmd_binding_map(&t, vm_id, shared, 0, 0x4000, 0x180000, 0) ==
              AGXKMD_ERR_ARGUMENT,
          "mapping with no read/write permission rejected");
    check(agxkmd_binding_map(&t, other_vm, private_bo, 0, 0x4000, 0x180000, 0x2u) ==
              AGXKMD_ERR_ARGUMENT,
          "private BO cannot cross VM boundary");
    check(agxkmd_binding_map(&t, vm_id, private_bo, 0x8000, 0x4000, 0x180000, 0x2u) ==
              AGXKMD_ERR_ARGUMENT,
          "BO offset plus range overflow rejected");

    /* A strict-middle unmap splits the mapping and advances the right
     * physical offset while retaining both binding references. */
    check(agxkmd_binding_unmap(&t, vm_id, 0x104000, 0x4000) == AGXKMD_OK,
          "middle-page unmap succeeds");
    check(agxkmd_binding_lookup(&t, vm_id, 0x100000, &binding) == AGXKMD_OK &&
              binding.range == 0x4000 && binding.offset == 0,
          "left split retained");
    check(agxkmd_binding_lookup(&t, vm_id, 0x104000, &binding) == AGXKMD_ERR_NOT_FOUND,
          "unmapped hole absent");
    check(agxkmd_binding_lookup(&t, vm_id, 0x108000, &binding) == AGXKMD_OK &&
              binding.range == 0x4000 && binding.offset == 0x8000,
          "right split advances BO offset");
    check(agxkmd_vm_lookup(&t, vm_id, &vm) == AGXKMD_OK && vm.binding_count == 2,
          "middle unmap creates a second binding record");

    /* SINGLE_PAGE checks only one source page and retains its offset when a
     * repeated mapping is split. */
    check(agxkmd_binding_map(&t, vm_id, private_bo, 0x4000, 0x10000, 0x180000, 0xau) ==
              AGXKMD_OK,
          "single-page repeated mapping fits one source page");
    check(agxkmd_binding_unmap(&t, vm_id, 0x184000, 0x4000) == AGXKMD_OK,
          "single-page middle unmap");
    check(agxkmd_binding_lookup(&t, vm_id, 0x188000, &binding) == AGXKMD_OK &&
              binding.offset == 0x4000 && binding.range == 0x8000,
          "single-page right split retains source offset");

    {
        struct agxkmd_binding snapshot[4];
        struct agxkmd_binding snapshot_before[4];
        uint32_t required = 0;

        memset(snapshot, 0xa5, sizeof(snapshot));
        memcpy(snapshot_before, snapshot, sizeof(snapshot));

        check(agxkmd_binding_snapshot_vm(&t, vm_id, NULL, 0, &required) ==
                  AGXKMD_ERR_NO_SPACE && required == 4,
              "binding snapshot count-only query reports required capacity");
        check(agxkmd_binding_snapshot_vm(&t, vm_id, snapshot, 3, &required) ==
                  AGXKMD_ERR_NO_SPACE && required == 4,
              "binding snapshot refuses undersized destination");
        check(memcmp(snapshot, snapshot_before, sizeof(snapshot)) == 0,
              "undersized binding snapshot leaves destination untouched");
        check(agxkmd_binding_snapshot_vm(&t, vm_id, snapshot, 4, &required) ==
                  AGXKMD_OK && required == 4,
              "binding snapshot captures complete VM teardown set");
        for (uint32_t i = 0; i < required; i++)
            check(snapshot[i].in_use && snapshot[i].vm_id == vm_id,
                  "binding snapshot contains only requested live VM");
    }

    check(agxkmd_binding_drop_bo(&t, private_bo) == AGXKMD_OK,
          "drop all private BO mappings");
    check(agxkmd_bo_lookup(&t, private_bo, &bo) == AGXKMD_OK && bo.binding_count == 0,
          "drop BO clears binding references");
    check(agxkmd_binding_unmap(&t, vm_id, 0x100000, 0xc000) == AGXKMD_OK,
          "unmap all remaining shared mapping fragments and holes");
    check(agxkmd_bo_close(&t, shared) == AGXKMD_OK, "shared BO closes after unmap");
    check(agxkmd_bo_close(&t, private_bo) == AGXKMD_OK, "private BO closes after unmap");
    check(agxkmd_vm_destroy(&t, vm_id) == AGXKMD_OK, "VM destroys after bindings and BOs gone");
    check(agxkmd_vm_destroy(&t, other_vm) == AGXKMD_OK, "second VM destroys cleanly");
}

/* ===================== agxkmd_validate ===================== */

static void test_validate_get_params(void)
{
    struct ntasi_kmd_uapi_get_params a = {0, 0, 0x1000, sizeof(struct ntasi_kmd_uapi_params_global)};
    check(agxkmd_validate_get_params(&a) == AGXKMD_OK, "get_params ok");

    struct ntasi_kmd_uapi_get_params bad = a;
    bad.param_group = 1;
    check(agxkmd_validate_get_params(&bad) == AGXKMD_ERR_ARGUMENT, "get_params nonzero param_group");

    bad = a;
    bad.pad = 1;
    check(agxkmd_validate_get_params(&bad) == AGXKMD_ERR_ARGUMENT, "get_params nonzero pad");

    bad = a;
    bad.pointer = 0;
    check(agxkmd_validate_get_params(&bad) == AGXKMD_ERR_ARGUMENT, "get_params null pointer");

    bad = a;
    bad.size = 0;
    check(agxkmd_validate_get_params(&bad) == AGXKMD_ERR_ARGUMENT, "get_params zero size");

    check(agxkmd_validate_get_params(NULL) == AGXKMD_ERR_ARGUMENT, "get_params null struct");
}

static void test_t6020_provisional_params(void)
{
    struct ntasi_kmd_uapi_params_global p;

    memset(&p, 0xa5, sizeof(p));
    agxkmd_t6020_params_provisional(&p);

    check(p.gpu_generation == 14, "T6020 generation is G14");
    check(p.gpu_variant == (uint32_t)'S', "T6020 variant is S");
    check(p.chip_id == 0x6020, "T6020 chip id");
    check(p.num_dies == 1, "T6020 single die");
    check(p.vm_start == 0x4000ull && p.vm_end == 0x7fffff8000ull,
          "T6020 user VA window");
    check(p.vm_kernel_min_size == 0x20000000ull, "T6020 minimum kernel VA window");
    check(p.max_commands_per_submission == 64 && p.max_attachments == 16,
          "T6020 submission limits");
    check(p.command_timestamp_frequency_hz == 1000000000ull,
          "T6020 command timestamp frequency");

    check(p.features == 0, "provisional params never claim soft faults");
    check(p.gpu_revision == 0 && p.num_clusters_total == 0 &&
              p.num_cores_per_cluster == 0 && p.max_frequency_khz == 0,
          "fused and binned fields remain undiscovered");
    for (size_t i = 0; i < NTASI_KMD_UAPI_MAX_CLUSTERS; i++)
        check(p.core_masks[i] == 0, "provisional core masks remain undiscovered");

    agxkmd_t6020_params_provisional(NULL);
}

static struct agxkmd_t6020_id_registers t6020_test_registers(void)
{
    struct agxkmd_t6020_id_registers registers = {
        .id_version = (6u << 24) | (3u << 16) | (0x21u << 8),
        .id_counts_1 = 10u | (2u << 8) | (1u << 16),
        .id_counts_2 = 4u << 16,
        .core_masks_g14x = {0x7ffffu, 0, 0},
    };
    return registers;
}

static void test_t6020_measured_params(void)
{
    struct agxkmd_t6020_id_registers registers = t6020_test_registers();
    struct agxkmd_t6020_identity identity;
    struct ntasi_kmd_uapi_params_global params;

    check(agxkmd_t6020_identity_decode(&registers, &identity) ==
              AGXKMD_T6020_ID_OK,
          "T6020 live identity decodes");
    check(identity.gpu_revision == 0x21u &&
              identity.num_clusters == 2u && identity.num_cores == 10u,
          "T6020 revision and topology decode exactly");
    check(identity.core_masks[0] == 0x3ffu &&
              identity.core_masks[1] == 0x1ffu &&
              identity.total_active_cores == 19u,
          "packed G14X core masks decode by cluster");
    check(agxkmd_t6020_params_measured(
              &registers, 1398000u, true, &params) == AGXKMD_T6020_ID_OK,
          "measured GET_PARAMS payload builds");
    check(params.features == NTASI_KMD_UAPI_FEATURE_SOFT_FAULTS &&
              params.gpu_revision == 0x21u &&
              params.num_clusters_total == 2u &&
              params.num_cores_per_cluster == 10u &&
              params.max_frequency_khz == 1398000u &&
              params.core_masks[0] == 0x3ffu &&
              params.core_masks[1] == 0x1ffu,
          "measured GET_PARAMS contains no provisional identity fields");

    registers.id_version = (5u << 24) | (3u << 16) | (0x21u << 8);
    check(agxkmd_t6020_identity_decode(&registers, &identity) ==
              AGXKMD_T6020_ID_ERR_VERSION,
          "non-G14X hardware code rejected");
    registers = t6020_test_registers();
    registers.id_counts_1 = 10u | (3u << 8) | (1u << 16);
    check(agxkmd_t6020_identity_decode(&registers, &identity) ==
              AGXKMD_T6020_ID_ERR_TOPOLOGY,
          "more than two T6020 clusters rejected");
    registers = t6020_test_registers();
    registers.core_masks_g14x[0] |= 1u << 20;
    check(agxkmd_t6020_identity_decode(&registers, &identity) ==
              AGXKMD_T6020_ID_ERR_CORE_MASK,
          "leftover packed core-mask bits rejected");
    registers = t6020_test_registers();
    registers.core_masks_g14x[0] &= ~(0x3ffu << 10);
    check(agxkmd_t6020_identity_decode(&registers, &identity) ==
              AGXKMD_T6020_ID_ERR_CORE_MASK,
          "empty cluster mask rejected");
    check(agxkmd_t6020_params_measured(
              &registers, 0, false, &params) ==
              AGXKMD_T6020_ID_ERR_FREQUENCY,
          "unmeasured maximum frequency rejected");
    check(agxkmd_t6020_identity_decode(NULL, &identity) ==
              AGXKMD_T6020_ID_ERR_ARGUMENT &&
              agxkmd_t6020_identity_decode(&registers, NULL) ==
                  AGXKMD_T6020_ID_ERR_ARGUMENT,
          "identity decoder rejects null arguments");
}

/*
 * GET_PARAMS publication.
 *
 * The 0.8.23.0 defect this pins down: the KMD measured a complete T6020
 * identity at D0Entry stage 11, firmware boot then failed open at stage 12
 * (calibration_rc = -2, Mu placeholders), and GET_PARAMS -- which gated on
 * FirmwareBooted -- published the provisional record with zero clusters. Mesa
 * agx_chip_from_params() returns AGX_CHIP_UNKNOWN for zero clusters, so
 * Honeykrisp enumerated no physical device. Measurement, not firmware, decides.
 */
static void test_t6020_params_publish(void)
{
    struct agxkmd_t6020_id_registers registers = t6020_test_registers();
    struct ntasi_kmd_uapi_params_global measured;
    struct ntasi_kmd_uapi_params_global out;

    check(agxkmd_t6020_params_measured(
              &registers, 1398000u, false, &measured) == AGXKMD_T6020_ID_OK,
          "publication fixture measures");

    memset(&out, 0xa5, sizeof(out));
    check(agxkmd_t6020_params_publish(true, &measured, &out) ==
              AGXKMD_T6020_PARAMS_MEASURED,
          "a complete measurement is published regardless of firmware state");
    check(out.num_clusters_total == 2u && out.num_cores_per_cluster == 10u &&
              out.max_frequency_khz == 1398000u &&
              out.core_masks[0] == 0x3ffu && out.core_masks[1] == 0x1ffu &&
              out.gpu_revision == 0x21u,
          "the published record is the measured record verbatim");
    /* The exact predicate Mesa applies: generation 14 with >1 cluster is
     * AGX_CHIP_G14X, generation 14 with 0 clusters is AGX_CHIP_UNKNOWN. */
    check(out.gpu_generation == 14u && out.num_clusters_total > 1u,
          "the published record selects G14X in agx_chip_from_params()");

    memset(&out, 0xa5, sizeof(out));
    check(agxkmd_t6020_params_publish(false, &measured, &out) ==
              AGXKMD_T6020_PARAMS_PROVISIONAL,
          "nothing measured means nothing published");
    check(out.num_clusters_total == 0u && out.max_frequency_khz == 0u,
          "the unmeasured fallback stays the provisional identity");

    check(agxkmd_t6020_params_publish(true, NULL, &out) ==
              AGXKMD_T6020_PARAMS_PROVISIONAL,
          "a null measurement is not believed");
    check(agxkmd_t6020_params_publish(true, &measured, NULL) ==
              AGXKMD_T6020_PARAMS_PROVISIONAL,
          "publication rejects a null destination");

    /* Every way a record can be half-measured must fall back, because a
     * partial topology produces a wrong device model rather than no device. */
    {
        struct ntasi_kmd_uapi_params_global broken;

        broken = measured;
        broken.num_clusters_total = 0;
        check(agxkmd_t6020_params_publish(true, &broken, &out) ==
                  AGXKMD_T6020_PARAMS_PROVISIONAL,
              "zero clusters is not a measurement");

        broken = measured;
        broken.num_clusters_total = 3;
        check(agxkmd_t6020_params_publish(true, &broken, &out) ==
                  AGXKMD_T6020_PARAMS_PROVISIONAL,
              "more than two T6020 clusters is not a measurement");

        broken = measured;
        broken.num_cores_per_cluster = 0;
        check(agxkmd_t6020_params_publish(true, &broken, &out) ==
                  AGXKMD_T6020_PARAMS_PROVISIONAL,
              "zero cores per cluster is not a measurement");

        broken = measured;
        broken.max_frequency_khz = 0;
        check(agxkmd_t6020_params_publish(true, &broken, &out) ==
                  AGXKMD_T6020_PARAMS_PROVISIONAL,
              "an unread _DSD maximum frequency is not a measurement");

        broken = measured;
        broken.core_masks[1] = 0;
        check(agxkmd_t6020_params_publish(true, &broken, &out) ==
                  AGXKMD_T6020_PARAMS_PROVISIONAL,
              "an empty in-range cluster mask is not a measurement");

        broken = measured;
        broken.core_masks[2] = 1;
        check(agxkmd_t6020_params_publish(true, &broken, &out) ==
                  AGXKMD_T6020_PARAMS_PROVISIONAL,
              "a mask past num_clusters_total is not a measurement");

        broken = measured;
        broken.core_masks[0] = 0x7ffu; /* 11 bits, only 10 cores exist */
        check(agxkmd_t6020_params_publish(true, &broken, &out) ==
                  AGXKMD_T6020_PARAMS_PROVISIONAL,
              "a mask wider than num_cores_per_cluster is not a measurement");

        broken = measured;
        broken.chip_id = 0x6021;
        check(agxkmd_t6020_params_publish(true, &broken, &out) ==
                  AGXKMD_T6020_PARAMS_PROVISIONAL,
              "a record that is not this driver's pinned T6020 is refused");

        broken = measured;
        broken.vm_end = 0;
        check(agxkmd_t6020_params_publish(true, &broken, &out) ==
                  AGXKMD_T6020_PARAMS_PROVISIONAL,
              "a record with no user VA window is refused");
    }

    /* A single-cluster G14 part is a legitimate measurement even though this
     * board is not one; it must publish, and it selects G14G in Mesa. */
    {
        struct agxkmd_t6020_id_registers single = t6020_test_registers();
        struct ntasi_kmd_uapi_params_global one_cluster;

        single.id_counts_1 = 10u | (1u << 8) | (1u << 16);
        single.core_masks_g14x[0] = 0x3ffu;
        check(agxkmd_t6020_params_measured(
                  &single, 1398000u, false, &one_cluster) ==
                  AGXKMD_T6020_ID_OK,
              "a one-cluster G14 measurement decodes");
        check(agxkmd_t6020_params_publish(true, &one_cluster, &out) ==
                  AGXKMD_T6020_PARAMS_MEASURED,
              "a one-cluster measurement is published as measured");
        check(out.num_clusters_total == 1u && out.core_masks[0] == 0x3ffu &&
                  out.core_masks[1] == 0,
              "a one-cluster measurement reports exactly one mask");
    }
}

static void test_validate_vm_create(void)
{
    struct ntasi_kmd_uapi_vm_create a = {
        AGXKMD_VM_USER_END - AGXKMD_VM_KERNEL_MIN_SIZE,
        AGXKMD_VM_USER_END,
        0,
        0,
    };
    check(agxkmd_validate_vm_create(&a) == AGXKMD_OK, "vm_create ok");

    struct ntasi_kmd_uapi_vm_create bad = a;
    bad.pad = 1;
    check(agxkmd_validate_vm_create(&bad) == AGXKMD_ERR_ARGUMENT, "vm_create nonzero pad");

    bad = a;
    bad.kernel_start = bad.kernel_end;
    check(agxkmd_validate_vm_create(&bad) == AGXKMD_ERR_ARGUMENT, "vm_create start==end rejected");

    bad = a;
    bad.kernel_end = a.kernel_start + 1; /* not page aligned */
    check(agxkmd_validate_vm_create(&bad) == AGXKMD_ERR_ARGUMENT, "vm_create unaligned end rejected");

    bad = a;
    bad.kernel_start = bad.kernel_end - NTASI_AGX_UAT_PAGE_SIZE;
    check(agxkmd_validate_vm_create(&bad) == AGXKMD_ERR_ARGUMENT,
          "vm_create undersized kernel carveout rejected");

    bad = a;
    bad.kernel_end = AGXKMD_VM_USER_END + NTASI_AGX_UAT_PAGE_SIZE;
    check(agxkmd_validate_vm_create(&bad) == AGXKMD_ERR_ARGUMENT,
          "vm_create beyond usable VA window rejected");
}

static void test_validate_vm_bind(void)
{
    struct ntasi_kmd_uapi_vm_bind hdr = {1, 2, sizeof(struct ntasi_kmd_uapi_gem_bind_op), 0, 0x9000};
    check(agxkmd_validate_vm_bind_header(&hdr) == AGXKMD_OK, "vm_bind header ok");

    struct ntasi_kmd_uapi_vm_bind bad = hdr;
    bad.stride = sizeof(struct ntasi_kmd_uapi_gem_bind_op) - 1;
    check(agxkmd_validate_vm_bind_header(&bad) == AGXKMD_ERR_ARGUMENT, "vm_bind stride too small");

    bad = hdr;
    bad.vm_id = 0;
    check(agxkmd_validate_vm_bind_header(&bad) == AGXKMD_ERR_ARGUMENT, "vm_bind vm_id 0 rejected");

    bad = hdr;
    bad.num_binds = AGXKMD_MAX_BIND_OPS_PER_CALL + 1;
    check(agxkmd_validate_vm_bind_header(&bad) == AGXKMD_ERR_ARGUMENT, "vm_bind num_binds too large");

    bad = hdr;
    bad.userptr = 0;
    check(agxkmd_validate_vm_bind_header(&bad) == AGXKMD_ERR_ARGUMENT,
          "vm_bind null userptr with nonzero count rejected");

    bad = hdr;
    bad.userptr = UINT64_MAX - sizeof(struct ntasi_kmd_uapi_gem_bind_op) + 1u;
    check(agxkmd_validate_vm_bind_header(&bad) == AGXKMD_ERR_ARGUMENT,
          "vm_bind user array address overflow rejected");

    /* num_binds == 0 with userptr == 0 is fine (a no-op bind call). */
    struct ntasi_kmd_uapi_vm_bind empty = {1, 0, sizeof(struct ntasi_kmd_uapi_gem_bind_op), 0, 0};
    check(agxkmd_validate_vm_bind_header(&empty) == AGXKMD_OK, "vm_bind zero binds ok");

    struct ntasi_kmd_uapi_gem_bind_op op = {NTASI_KMD_UAPI_BIND_READ, 7, 0x4000, 0x4000, 0x100000000ull};
    check(agxkmd_validate_gem_bind_op(&op) == AGXKMD_OK, "gem_bind_op ok");

    struct ntasi_kmd_uapi_gem_bind_op badop = op;
    badop.offset = 1;
    check(agxkmd_validate_gem_bind_op(&badop) == AGXKMD_ERR_ARGUMENT, "gem_bind_op unaligned offset");

    badop = op;
    badop.handle = 0;
    check(agxkmd_validate_gem_bind_op(&badop) == AGXKMD_ERR_ARGUMENT, "gem_bind_op zero handle on bind");

    struct ntasi_kmd_uapi_gem_bind_op unbind = {NTASI_KMD_UAPI_BIND_UNBIND, 0, 0x4000, 0x4000, 0x100000000ull};
    check(agxkmd_validate_gem_bind_op(&unbind) == AGXKMD_ERR_ARGUMENT,
          "gem_bind_op unbind requires zero offset");
    unbind.offset = 0;
    check(agxkmd_validate_gem_bind_op(&unbind) == AGXKMD_OK,
          "gem_bind_op strict unbind accepted");

    badop = op;
    badop.flags = 0;
    check(agxkmd_validate_gem_bind_op(&badop) == AGXKMD_ERR_ARGUMENT,
          "gem_bind_op requires read or write");

    badop = op;
    badop.addr = UINT64_MAX - (NTASI_AGX_UAT_PAGE_SIZE - 1u);
    badop.range = NTASI_AGX_UAT_PAGE_SIZE;
    check(agxkmd_validate_gem_bind_op(&badop) == AGXKMD_ERR_ARGUMENT,
          "gem_bind_op VA overflow rejected");

    badop = op;
    badop.flags = 0xFFu;
    check(agxkmd_validate_gem_bind_op(&badop) == AGXKMD_ERR_ARGUMENT, "gem_bind_op unknown flag bits");
}

static void test_validate_gem_create(void)
{
    struct ntasi_kmd_uapi_gem_create a = {0x10000, NTASI_KMD_UAPI_GEM_WRITEBACK, 0, 0, 0};
    check(agxkmd_validate_gem_create(&a) == AGXKMD_OK, "gem_create shared ok");

    struct ntasi_kmd_uapi_gem_create priv = {0x10000, NTASI_KMD_UAPI_GEM_VM_PRIVATE, 3, 0, 0};
    check(agxkmd_validate_gem_create(&priv) == AGXKMD_OK, "gem_create vm-private with vm_id ok");

    struct ntasi_kmd_uapi_gem_create bad = priv;
    bad.vm_id = 0;
    check(agxkmd_validate_gem_create(&bad) == AGXKMD_ERR_ARGUMENT,
          "gem_create vm-private without vm_id rejected");

    bad = a;
    bad.size = 0;
    check(agxkmd_validate_gem_create(&bad) == AGXKMD_ERR_ARGUMENT, "gem_create zero size rejected");

    bad = a;
    bad.flags = 0xFFu;
    check(agxkmd_validate_gem_create(&bad) == AGXKMD_ERR_ARGUMENT, "gem_create unknown flag bits");

    bad = a;
    bad.pad = 1;
    check(agxkmd_validate_gem_create(&bad) == AGXKMD_ERR_ARGUMENT, "gem_create nonzero pad");
}

static void test_validate_gem_bind_object(void)
{
    struct ntasi_kmd_uapi_gem_bind_object bind = {NTASI_KMD_UAPI_BIND_OBJECT_OP_BIND, 0, 5, 0, 0, 0x1000, 0, 0};
    check(agxkmd_validate_gem_bind_object(&bind) == AGXKMD_OK, "gem_bind_object bind ok");

    struct ntasi_kmd_uapi_gem_bind_object unbind = {NTASI_KMD_UAPI_BIND_OBJECT_OP_UNBIND, 0, 0, 0, 0, 0, 9, 0};
    check(agxkmd_validate_gem_bind_object(&unbind) == AGXKMD_OK, "gem_bind_object unbind ok");

    struct ntasi_kmd_uapi_gem_bind_object bad = bind;
    bad.op = 7;
    check(agxkmd_validate_gem_bind_object(&bad) == AGXKMD_ERR_ARGUMENT, "gem_bind_object bad op");

    bad = bind;
    bad.vm_id = 1;
    check(agxkmd_validate_gem_bind_object(&bad) == AGXKMD_ERR_ARGUMENT, "gem_bind_object vm_id must be MBZ");

    bad = bind;
    bad.handle = 0;
    check(agxkmd_validate_gem_bind_object(&bad) == AGXKMD_ERR_ARGUMENT, "gem_bind_object bind needs handle");
}

static void test_validate_queue_submit(void)
{
    struct ntasi_kmd_uapi_queue_create q = {0, 1, NTASI_KMD_UAPI_PRIORITY_HIGH, 0, 0};
    check(agxkmd_validate_queue_create(&q) == AGXKMD_OK, "queue_create ok");

    struct ntasi_kmd_uapi_queue_create badq = q;
    badq.priority = NTASI_KMD_UAPI_PRIORITY_REALTIME + 1;
    check(agxkmd_validate_queue_create(&badq) == AGXKMD_ERR_ARGUMENT, "queue_create bad priority");

    badq = q;
    badq.vm_id = 0;
    check(agxkmd_validate_queue_create(&badq) == AGXKMD_ERR_ARGUMENT, "queue_create vm_id 0");

    struct ntasi_kmd_uapi_submit s = {0x1000, 0x2000, 0, 1, 1, 1, 0x40, 0};
    check(agxkmd_validate_submit_header(&s) == AGXKMD_OK, "submit header ok");

    struct ntasi_kmd_uapi_submit bads = s;
    bads.cmdbuf_size = 0;
    check(agxkmd_validate_submit_header(&bads) == AGXKMD_ERR_ARGUMENT, "submit zero cmdbuf_size");

    bads = s;
    bads.cmdbuf_size = AGXKMD_MAX_CMDBUF_BYTES + 1;
    check(agxkmd_validate_submit_header(&bads) == AGXKMD_ERR_ARGUMENT, "submit cmdbuf_size too large");

    bads = s;
    bads.in_sync_count = AGXKMD_MAX_SYNCS_PER_SUBMIT + 1;
    check(agxkmd_validate_submit_header(&bads) == AGXKMD_ERR_ARGUMENT, "submit too many in-syncs");

    bads = s;
    bads.syncs = 0;
    check(agxkmd_validate_submit_header(&bads) == AGXKMD_ERR_ARGUMENT,
          "submit null syncs with nonzero counts rejected");

    struct ntasi_kmd_uapi_cmd_header h = {NTASI_KMD_UAPI_CMD_RENDER, 0x20, NTASI_KMD_UAPI_BARRIER_NONE,
                                           NTASI_KMD_UAPI_BARRIER_NONE};
    check(agxkmd_validate_cmd_header(&h, 0x40) == AGXKMD_OK, "cmd_header fits");
    check(agxkmd_validate_cmd_header(&h, 0x10) == AGXKMD_ERR_ARGUMENT, "cmd_header overruns remaining");
    check(agxkmd_validate_cmd_header(&h, 4) == AGXKMD_ERR_ARGUMENT, "cmd_header smaller than header itself");

    struct ntasi_kmd_uapi_cmd_header badh = h;
    badh.cmd_type = 99;
    check(agxkmd_validate_cmd_header(&badh, 0x40) == AGXKMD_ERR_ARGUMENT, "cmd_header bad type");

    struct ntasi_kmd_uapi_sync sy = {NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ, 4, 10};
    check(agxkmd_validate_sync_entry(&sy) == AGXKMD_OK, "sync entry ok");
    struct ntasi_kmd_uapi_sync badsy = sy;
    badsy.handle = 0;
    check(agxkmd_validate_sync_entry(&badsy) == AGXKMD_ERR_ARGUMENT, "sync entry zero handle");
}

static void test_validate_syncobj_and_gem_ext(void)
{
    struct ntasi_kmd_uapi_syncobj_create c = {0, NTASI_KMD_UAPI_SYNCOBJ_CREATE_SIGNALED};
    check(agxkmd_validate_syncobj_create(&c) == AGXKMD_OK, "syncobj_create ok");
    c.flags = 0xFF;
    check(agxkmd_validate_syncobj_create(&c) == AGXKMD_ERR_ARGUMENT, "syncobj_create bad flags");

    struct ntasi_kmd_uapi_syncobj_wait w = {0x1000, 1000, 1, 0, 0, 0, 0};
    check(agxkmd_validate_syncobj_wait(&w) == AGXKMD_OK, "syncobj_wait ok");
    struct ntasi_kmd_uapi_syncobj_wait badw = w;
    badw.count_handles = NTASI_KMD_SYNCOBJ_MAX_WAIT_POINTS + 1;
    check(agxkmd_validate_syncobj_wait(&badw) == AGXKMD_ERR_ARGUMENT, "syncobj_wait too many handles");
    badw = w;
    badw.count_handles = 0;
    check(agxkmd_validate_syncobj_wait(&badw) == AGXKMD_ERR_ARGUMENT, "syncobj_wait zero handles");

    struct ntasi_kmd_uapi_syncobj_timeline_array query = {0x1000, 0x2000, 2, NTASI_KMD_UAPI_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED};
    check(agxkmd_validate_syncobj_timeline_array(&query, true) == AGXKMD_OK, "timeline_array query ok");
    struct ntasi_kmd_uapi_syncobj_timeline_array sig = {0x1000, 0x2000, 2, 0};
    check(agxkmd_validate_syncobj_timeline_array(&sig, false) == AGXKMD_OK, "timeline_array signal ok");
    struct ntasi_kmd_uapi_syncobj_timeline_array badsig = sig;
    badsig.flags = 1;
    check(agxkmd_validate_syncobj_timeline_array(&badsig, false) == AGXKMD_ERR_ARGUMENT,
          "timeline_array signal flags must be MBZ");

    struct ntasi_kmd_uapi_syncobj_transfer tr = {1, 2, 0, 5, 0, 0};
    check(agxkmd_validate_syncobj_transfer(&tr) == AGXKMD_OK, "syncobj_transfer ok");
    struct ntasi_kmd_uapi_syncobj_transfer badtr = tr;
    badtr.flags = 1;
    check(agxkmd_validate_syncobj_transfer(&badtr) == AGXKMD_ERR_ARGUMENT, "syncobj_transfer flags MBZ");

    struct ntasi_kmd_uapi_gem_mmap m = {3, 0, 0, 0};
    check(agxkmd_validate_gem_mmap(&m) == AGXKMD_OK, "gem_mmap fixed_va=0 ok");
    m.fixed_va = NTASI_AGX_UAT_PAGE_SIZE * 4;
    check(agxkmd_validate_gem_mmap(&m) == AGXKMD_OK, "gem_mmap aligned fixed_va ok");
    m.fixed_va = 1;
    check(agxkmd_validate_gem_mmap(&m) == AGXKMD_ERR_ARGUMENT, "gem_mmap unaligned fixed_va rejected");

    struct ntasi_kmd_uapi_gem_close gc = {3, 0};
    check(agxkmd_validate_gem_close(&gc) == AGXKMD_OK, "gem_close ok");
    gc.handle = 0;
    check(agxkmd_validate_gem_close(&gc) == AGXKMD_ERR_ARGUMENT, "gem_close zero handle");
}

/* ===================== agxkmd_dispatch ===================== */

static void test_dispatch_id_from_ctl(void)
{
    uint32_t id;

    check(agxkmd_ioctl_id_from_ctl(NTASI_KMD_UAPI_CTL(NTASI_KMD_UAPI_GET_PARAMS), &id) == 0,
          "dispatch decodes GET_PARAMS ctl");
    check(id == NTASI_KMD_UAPI_GET_PARAMS, "decoded id == GET_PARAMS");

    check(agxkmd_ioctl_id_from_ctl(NTASI_KMD_UAPI_CTL(NTASI_KMD_UAPI_SUBMIT), &id) == 0,
          "dispatch decodes SUBMIT ctl");
    check(id == NTASI_KMD_UAPI_SUBMIT, "decoded id == SUBMIT");

    check(agxkmd_ioctl_id_from_ctl(NTASI_KMD_UAPI_CTL(NTASI_KMD_UAPI_EXT_GEM_MUNMAP), &id) == 0,
          "dispatch decodes GEM_MUNMAP ctl (last ext id)");
    check(id == NTASI_KMD_UAPI_EXT_GEM_MUNMAP, "decoded id == GEM_MUNMAP");

    /* Round-trip every id the driver is expected to register. */
    for (uint32_t i = 0; i < AGXKMD_IOCTL_ID_COUNT; i++) {
        uint32_t got = 0xFFFFFFFFu;
        check(agxkmd_ioctl_id_from_ctl(NTASI_KMD_UAPI_CTL(i), &got) == 0, "dispatch round-trip decodes");
        check(got == i, "dispatch round-trip id matches");
    }

    check(agxkmd_ioctl_id_from_ctl(0xDEADBEEFu, &id) == -1, "dispatch rejects unknown ctl");
    check(agxkmd_ioctl_id_from_ctl(NTASI_KMD_UAPI_CTL(0), NULL) == -1, "dispatch rejects null out_id");
    check(AGXKMD_IOCTL_ID_COUNT == 23u, "23 total recognized ioctl ids (11 pinned + 12 extension)");
}

static void test_dispatch_device_loss_allowlist(void)
{
    static const uint32_t allowed[] = {
        NTASI_KMD_UAPI_GET_PARAMS,
        NTASI_KMD_UAPI_GET_TIME,
        NTASI_KMD_UAPI_VM_DESTROY,
        NTASI_KMD_UAPI_GEM_MMAP_OFFSET,
        NTASI_KMD_UAPI_GEM_BIND_OBJECT,
        NTASI_KMD_UAPI_QUEUE_DESTROY,
        NTASI_KMD_UAPI_EXT_SYNCOBJ_DESTROY,
        NTASI_KMD_UAPI_EXT_GEM_CLOSE,
        NTASI_KMD_UAPI_EXT_GEM_MMAP,
        NTASI_KMD_UAPI_EXT_GEM_MUNMAP,
    };

    for (uint32_t id = 0; id < AGXKMD_IOCTL_ID_COUNT; id++) {
        bool expected_allowed = false;

        for (uint32_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++)
            if (id == allowed[i])
                expected_allowed = true;

        check(agxkmd_ioctl_allowed_after_device_loss(id) == expected_allowed,
              "device-loss dispatch classification is exhaustive");
    }

    check(agxkmd_ioctl_allowed_after_device_loss(
              NTASI_KMD_UAPI_EXT_GEM_MMAP),
          "device loss still permits GEM_MMAP readback");
    check(agxkmd_ioctl_allowed_after_device_loss(
              NTASI_KMD_UAPI_EXT_GEM_MUNMAP),
          "device loss still permits GEM_MUNMAP cleanup");
    check(agxkmd_ioctl_allowed_after_device_loss(
              NTASI_KMD_UAPI_EXT_GEM_CLOSE),
          "device loss still permits GEM_CLOSE cleanup");
    check(!agxkmd_ioctl_allowed_after_device_loss(
              AGXKMD_IOCTL_ID_COUNT),
          "device loss rejects an unknown ioctl id");
}

static void test_t6000_measured_params(void)
{
    struct agxkmd_t6000_id_registers registers;
    struct agxkmd_t6000_identity identity;
    struct ntasi_kmd_uapi_params_global p;
    struct ntasi_kmd_uapi_params_global out;

    memset(&registers, 0, sizeof(registers));
    registers.id_version = 0x04031000u;
    registers.id_counts_1 = 8u;
    registers.id_counts_2 = 4u << 16;
    registers.id_clusters = 2u << 12;
    registers.core_masks[0] = 0x0000ffffu;
    registers.core_masks[1] = 0u;

    agxkmd_t6000_params_provisional(&p);
    check(p.gpu_generation == 13u && p.gpu_variant == (uint32_t)'S' &&
              p.chip_id == 0x6000u && p.num_dies == 1u,
          "T6000 provisional identity is G13S/0x6000");
    check(p.vm_start == 0x4000ull && p.vm_end == 0x7fffff8000ull &&
              p.vm_kernel_min_size == 0x20000000ull,
          "T6000 keeps the G13/G14 39-bit VM window");

    check(agxkmd_t6000_identity_decode(&registers, &identity) ==
              AGXKMD_T6020_ID_OK,
          "decode T6000 ID_VERSION generation 4, variant S");
    check(identity.num_clusters == 2u && identity.num_cores == 8u &&
              identity.core_masks[0] == 0xffu &&
              identity.core_masks[1] == 0xffu &&
              identity.total_active_cores == 16u &&
              identity.num_gps == 4u,
          "T6000 two-cluster/eight-core topology and split core masks");
    check(agxkmd_t6000_params_measured(&registers, 1296000u, false, &p) ==
              AGXKMD_T6020_ID_OK,
          "build T6000 GET_PARAMS from measured identity");
    check(p.gpu_generation == 13u && p.num_clusters_total == 2u &&
              p.num_cores_per_cluster == 8u &&
              p.core_masks[0] == 0xffu && p.core_masks[1] == 0xffu &&
              p.max_frequency_khz == 1296000u,
          "T6000 measured record carries generation, masks and max frequency");
    check(agxkmd_t6000_params_publish(true, &p, &out) ==
              AGXKMD_T6020_PARAMS_MEASURED &&
              out.gpu_generation == 13u && out.num_clusters_total == 2u,
          "T6000 publish accepts a complete G13 record");
    out.gpu_generation = 14u;
    check(agxkmd_t6000_params_publish(true, &out, &p) ==
              AGXKMD_T6020_PARAMS_PROVISIONAL &&
              p.gpu_generation == 13u,
          "T6000 publish refuses a G14X-labelled record");

    registers.id_version = 0x06031000u;
    check(agxkmd_t6000_identity_decode(&registers, &identity) ==
              AGXKMD_T6020_ID_ERR_VERSION,
          "T6000 decoder rejects the G14X generation code");
    registers.id_version = 0x04031000u;
    registers.id_clusters = 0u;
    check(agxkmd_t6000_identity_decode(&registers, &identity) ==
              AGXKMD_T6020_ID_ERR_TOPOLOGY,
          "T6000 decoder rejects zero clusters");
    registers.id_clusters = 2u << 12;
    registers.core_masks[0] = 0x0001ffffu;
    check(agxkmd_t6000_identity_decode(&registers, &identity) ==
              AGXKMD_T6020_ID_ERR_CORE_MASK,
          "T6000 decoder rejects leftover core-mask bits");
}

int main(void)
{
    test_objtable_vm();
    test_objtable_vm_exhaustion();
    test_objtable_bo();
    test_objtable_queue();
    test_objtable_bindings();

    test_validate_get_params();
    test_t6020_provisional_params();
    test_t6020_measured_params();
    test_t6020_params_publish();
    test_t6000_measured_params();
    test_validate_vm_create();
    test_validate_vm_bind();
    test_validate_gem_create();
    test_validate_gem_bind_object();
    test_validate_queue_submit();
    test_validate_syncobj_and_gem_ext();

    test_dispatch_id_from_ctl();
    test_dispatch_device_loss_allowlist();

    printf("agxkmd-portable: ioctl validation + object-table contract passed\n");
    return 0;
}
