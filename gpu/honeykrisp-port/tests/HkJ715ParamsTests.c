/* SPDX-License-Identifier: MIT */
/*
 * J715 (MacBook Air 15" M4: T8132, G16G, GPU firmware 25G83) GET_PARAMS
 * through the unified-windows D3DKMT winsys, end to end on the host: the
 * first Mesa that runs on AppleAgxWddm's profile 23 (the agx16 G16G backend)
 * is vulkan_aurora.dll (Mesa src/aurora), and this is what it has to agree on
 * with the KMD before a hardware run.
 *
 * The 616 parameter bytes come from the KMD's own builder
 * (drivers/AppleAgxWddm/core/agxw_agx3_params.c) for the identity the J715
 * boot measured (sessions 182 and 184: ID_VERSION 0x0a021100, revision 0x11,
 * ID_COUNTS_1 0x0011010a = one die, one cluster of 10 cores, core mask 0x3ff)
 * and the identity blob the KMD answers UMDRIVERPRIVATE with
 * (km/AppleAgxWddm.c, km/AppleAgxWddmUnifiedGpu.c AgxwG17PublishParams:
 * submit-private v5, as before G5 and with the driver-key switch
 * AgxwJ715OffscreenV6 = 0 since G5b; section 8 takes the v6 the start offers
 * by default; no DIRECT_WB_CLEAN on J715, the gate-policy bit). They
 * then drive the winsys core (src/aurora/lib/agx_d3dkmt_core.c) and Mesa's
 * chip table (agx_chip.c, through HkJ715ChipAdmission.c) as the first run
 * does:
 *   1. the bytes and their refusals;
 *   2. identity parse and the params/identity match;
 *   3. chip admission (G16G, native AGX3, no M5 guard);
 *   4. the user VA layout and the native-AGX3 VM plan, which must keep out of
 *      both J715 driver ranges [0x10_0200_0000, 0x10_8000_0000) and
 *      [0x70_0000_0000, 0x71_0000_0000), with every window user VA to the
 *      KMD's profile too;
 *   5. a context at 2^40 (the only USC base profile 23 accepts);
 *   6. binds through the production policy, among them the read+execute
 *      shader window, write-only and single-page mappings, each one a
 *      DriverProtection the KMD's validator accepts;
 *   7. a v3 submit as d3dkmt_submit() builds it, accepted by
 *      agxw_profile_submit_private_validate for profile 23;
 *   8. submit private v6, which the identity offers since G5 (render
 *      package 0.2.715.7): records built with Mesa's own read-set rule,
 *      write-set builder (agx_primary_write.h) and conservative-write
 *      predicate, as d3dkmt_submit() builds them (a compute's conservative
 *      set, a render into a CPU-mappable target, a deferred-clear fill, 20
 *      write ranges), taken by Mesa's own check and by profile 23's (G5
 *      refused every one with a write: session 190, G5b).
 *
 * Built and run by run-host-tests.sh against MESA_SOURCE (a unified-windows
 * Mesa, src/aurora) and this tree's contract core.
 */
#include "agx_abi.h"
#include "agx_d3dkmt_core.h"
#include "agx3c_va.h"
#include "agxw_agx3_params.h"
#include "agxw_profile.h"
#include "agx_primary_write.h"
#include "HkJ715ChipAdmission.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond)                                                            \
   do {                                                                        \
      checks++;                                                                \
      if (!(cond)) {                                                           \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
         failures++;                                                           \
      }                                                                        \
   } while (0)

/* The J715 USC window: Mesa puts every native-AGX3 shader heap at 2^40
 * (agx_device.c AGX_G17P_USC_WINDOW_BASE), the G16G firmware runs code only
 * with VA bit 40 set (2026-12-03), and profile 23 admits no other base. */
#define J715_USC_BASE (UINT64_C(1) << 40)

static const uint64_t driver_ranges[2][2] = {
   {UINT64_C(0x1002000000), UINT64_C(0x1080000000)},
   {UINT64_C(0x7000000000), UINT64_C(0x7100000000)},
};

static int
overlaps(uint64_t b0, uint64_t e0, uint64_t b1, uint64_t e1)
{
   return b0 < e1 && b1 < e0;
}

static int
touches_driver_range(uint64_t base, uint64_t size)
{
   for (unsigned i = 0; i < 2; ++i) {
      if (overlaps(base, base + size, driver_ranges[i][0], driver_ranges[i][1]))
         return 1;
   }
   return 0;
}

static void
identity_blob(const struct agxw_g17_params_global *kmd,
              struct agxw_adapter_identity *blob)
{
   /* AddDevice's header (km/AppleAgxWddm.c), then the device fields from the
    * published params and the gate-policy bit (AgxwG17PublishParams); J715
    * never adds AGXW_IDENTITY_FEAT_DIRECT_WB_CLEAN. */
   memset(blob, 0, sizeof(*blob));
   blob->magic = AGXW_ADAPTER_IDENTITY_MAGIC;
   blob->version = AGXW_ADAPTER_IDENTITY_VERSION;
   blob->struct_size = sizeof(*blob);
   blob->contract_version = AGXW_CONTRACT_VERSION;
   blob->submit_private_max_version = AGXW_SUBMIT_PRIVATE_VERSION_V5;
   agxw_g17_params_identity_fill(kmd, blob);
   blob->features |= AGXW_IDENTITY_FEAT_GATE_POLICY;
}

/* A v6 record as d3dkmt_submit() assembles it under the primary-write
 * contract (agx_device_d3dkmt.c, the v6 branch): the version and flags of
 * agxw_agreement.h section 2 plus HOST_WRITES_RELEASED, no syncs, the read
 * ranges, then the write set's ranges. Returns its size in bytes. */
struct hk_v6_record {
   struct agxw_submit_private_v6 header;
   struct agxw_submit_read_range
      ranges[AGXW_MAX_READ_RANGES_PER_SUBMIT + AGXW_MAX_PRIMARY_WRITE_RANGES];
};

static uint32_t
hk_v6_record(struct hk_v6_record *r, const struct agxw_submit_read_range *reads,
             uint32_t read_count, const struct agx_primary_write_set *writes)
{
   memset(r, 0, sizeof(*r));
   r->header.base.version = AGXW_AGREE_SUBMIT_VERSION;
   r->header.base.struct_size = sizeof(r->header);
   r->header.base.flags = AGXW_AGREE_V6_FLAGS | AGXW_SUBMIT_HOST_WRITES_RELEASED;
   r->header.read_range_count = read_count;
   r->header.primary_write_range_count = writes->count;
   memcpy(r->ranges, reads, read_count * sizeof(reads[0]));
   for (uint32_t i = 0; i < writes->count; ++i) {
      r->ranges[read_count + i].gpu_va = writes->ranges[i].address;
      r->ranges[read_count + i].length = writes->ranges[i].size;
   }
   return (uint32_t)(sizeof(r->header) +
                     (read_count + writes->count) * sizeof(r->ranges[0]));
}

int
main(void)
{
   const struct agxw_hardware_profile *j715 =
      agxw_profile_lookup(AGXW_PROFILE_J715);
   CHECK(j715 != NULL && j715->id == AGXW_PROFILE_J715);
   if (j715 == NULL)
      return 1;

   /* 1. The bytes, as the KMD produces them from the measured identity. */
   const struct agxw_g17_params_identity measured = {
      .id_version = 0x0a021100u,
      .id_counts_1 = 0x0011010au,
      .core_masks = {0x3ffu, 0u, 0u},
   };
   struct agxw_g17_params_global kmd;
   CHECK(agxw_g17_params_build(&measured, j715, &kmd) == AGXW_G17_PARAMS_OK);
   CHECK(sizeof(kmd) == AGX_D3DKMT_PARAMS_GLOBAL_SIZE);
   CHECK(kmd.gpu_generation == 16 && kmd.gpu_variant == 'G' &&
         kmd.gpu_revision == 0x11 && kmd.chip_id == 0x8132);
   CHECK(kmd.num_dies == 1 && kmd.num_clusters_total == 1 &&
         kmd.num_cores_per_cluster == 10 && kmd.core_masks[0] == 0x3ff &&
         kmd.core_masks[1] == 0);
   CHECK(kmd.usc_generation == 3 && kmd.gpu_hal_generation == 200);
   CHECK(kmd.features == 0);
   CHECK(kmd.max_frequency_khz == 1470000u);
   CHECK(kmd.max_commands_per_submission >= 1);
   CHECK(kmd.command_timestamp_frequency_hz == UINT64_C(1000000000));
   CHECK(kmd.vm_start == UINT64_C(0x4000) &&
         kmd.vm_end == (UINT64_C(1) << 42) - UINT64_C(0x8000) &&
         kmd.vm_start == j715->user_start && kmd.vm_end == j715->user_end);
   CHECK(kmd.vm_kernel_min_size != 0 &&
         kmd.vm_kernel_min_size <= driver_ranges[0][1] - driver_ranges[0][0]);
   {
      /* Another family, a second cluster or a stray core bit is refused. */
      struct agxw_g17_params_global bad;
      struct agxw_g17_params_identity id = measured;
      id.id_version = 0x0b022000u; /* J813's G17G */
      CHECK(agxw_g17_params_build(&id, j715, &bad) == AGXW_G17_PARAMS_ERR_NODEV);
      id = measured;
      id.id_counts_1 = 0x0011020au;
      CHECK(agxw_g17_params_build(&id, j715, &bad) != AGXW_G17_PARAMS_OK);
      id = measured;
      id.core_masks[1] = 1u;
      CHECK(agxw_g17_params_build(&id, j715, &bad) != AGXW_G17_PARAMS_OK);
   }
   uint8_t bytes[AGX_D3DKMT_PARAMS_GLOBAL_SIZE];
   memcpy(bytes, &kmd, sizeof(bytes));
   /* Mesa reads the escape payload through its own struct: same offsets. */
   CHECK(hk_j715_params_layout_matches());

   /* 2. Adapter recognition: identity and GET_PARAMS agree. */
   struct agxw_adapter_identity blob, id;
   struct agx_d3dkmt_policy policy;
   identity_blob(&kmd, &blob);
   CHECK((blob.features & AGXW_IDENTITY_FEAT_DIRECT_WB_CLEAN) == 0);
   CHECK(agx_d3dkmt_parse_identity(&blob, sizeof(blob), &policy, &id) ==
         AGX_D3DKMT_OK);
   CHECK(id.params_blob_size == AGX_D3DKMT_PARAMS_GLOBAL_SIZE &&
         id.submit_private_max_version == AGXW_SUBMIT_PRIVATE_VERSION_V5);
   CHECK(agx_d3dkmt_params_match_identity(&id, kmd.chip_id, kmd.gpu_generation,
                                          kmd.gpu_variant, kmd.gpu_revision));
   CHECK(!agx_d3dkmt_params_match_identity(&id, kmd.chip_id,
                                           kmd.gpu_generation,
                                           kmd.gpu_variant, 0x10u));
   {
      struct agxw_adapter_identity other = blob, scratch;
      struct agx_d3dkmt_policy p2;
      other.contract_version = AGXW_CONTRACT_VERSION + 1u;
      CHECK(agx_d3dkmt_parse_identity(&other, sizeof(other), &p2, &scratch) ==
            AGX_D3DKMT_ERR_INVAL);
      other = blob;
      other.params_blob_size = 592u; /* a G14-era reply */
      CHECK(agx_d3dkmt_parse_identity(&other, sizeof(other), &p2, &scratch) ==
            AGX_D3DKMT_ERR_INVAL);
   }
   /* The winsys hides every feature it does not translate; J715 publishes
    * none, so Mesa sees none (no VM_STATUS group, no soft faults). */
   CHECK(agx_d3dkmt_published_features(kmd.features, true) == 0);

   /* 3. Chip admission, as agx_open_device() decides it. */
   struct hk_j715_chip_report chip;
   CHECK(hk_j715_chip_report(bytes, sizeof(bytes), &chip) == 0);
   CHECK(chip.chip_is_g16g);
   CHECK(chip.driver_supported && chip.codegen_supported);
   CHECK(chip.native_agx3);
   CHECK(!chip.m5 && !chip.g18g_bringup);
   CHECK(!chip.g17_guard);
   CHECK(!chip.abi_gate_applies);
   {
      struct agxw_g17_params_global alt;
      uint8_t alt_bytes[AGX_D3DKMT_PARAMS_GLOBAL_SIZE];
      struct hk_j715_chip_report r;

      alt = kmd;
      alt.num_clusters_total = 2; /* not the T8132 topology */
      memcpy(alt_bytes, &alt, sizeof(alt_bytes));
      CHECK(hk_j715_chip_report(alt_bytes, sizeof(alt_bytes), &r) == 0 &&
            !r.driver_supported);
      alt = kmd;
      alt.gpu_hal_generation = 0; /* the legacy firmware interface */
      memcpy(alt_bytes, &alt, sizeof(alt_bytes));
      CHECK(hk_j715_chip_report(alt_bytes, sizeof(alt_bytes), &r) == 0 &&
            !r.driver_supported);
      alt = kmd;
      alt.chip_id = 0x8122; /* T8122 is not a G16G */
      memcpy(alt_bytes, &alt, sizeof(alt_bytes));
      CHECK(hk_j715_chip_report(alt_bytes, sizeof(alt_bytes), &r) == 0 &&
            !r.driver_supported);
      CHECK(hk_j715_chip_report(bytes, sizeof(bytes) - 1u, &r) == -1);
   }

   /* 4. The user VA layout every bind, read range, context and submit is
    * checked against, and VM_CREATE's reservations. */
   CHECK(agxw_va_layout_from_params_ex(kmd.gpu_generation, kmd.gpu_variant,
                                       kmd.vm_start, kmd.vm_end,
                                       kmd.vm_kernel_min_size,
                                       &policy.layout) == 0);
   CHECK(policy.layout.user_start == kmd.vm_start &&
         policy.layout.user_end == kmd.vm_end);
   CHECK(policy.layout.internal_start == driver_ranges[0][0] &&
         policy.layout.internal_end == driver_ranges[0][1] &&
         policy.layout.internal2_start == driver_ranges[1][0] &&
         policy.layout.internal2_end == driver_ranges[1][1]);
   CHECK(j715->private_start == driver_ranges[0][0] &&
         j715->private_end == driver_ranges[0][1] &&
         j715->private2_start == driver_ranges[1][0] &&
         j715->private2_end == driver_ranges[1][1]);
   /* The KMD and the winsys agree that neither driver range is user VA. */
   for (unsigned i = 0; i < 2; ++i) {
      CHECK(!agxw_profile_user_range(j715, driver_ranges[i][0], UINT64_C(0x4000)));
      CHECK(!agxw_profile_user_range(j715, driver_ranges[i][1] - UINT64_C(0x4000),
                                     UINT64_C(0x4000)));
      CHECK(!agxw_va_layout_range_is_user(&policy.layout, driver_ranges[i][0],
                                          UINT64_C(0x4000)));
   }

   /* agx_open_device(): the kernel heap is the top 32 GiB of the VM. */
   const uint64_t kernel_size = kmd.vm_kernel_min_size > (UINT64_C(32) << 30)
                                   ? kmd.vm_kernel_min_size
                                   : (UINT64_C(32) << 30);
   const uint64_t kernel_start = kmd.vm_end - kernel_size;
   const uint64_t kernel_end = kmd.vm_end;
   struct agx_d3dkmt_vm_plan plan;
   CHECK(agx_d3dkmt_plan_native_agx3_vm(&policy.layout, kmd.vm_start,
                                        kmd.vm_end, J715_USC_BASE,
                                        kernel_start, kernel_end,
                                        &plan) == AGX_D3DKMT_OK);
   /* Every window Honeykrisp binds is reserved, none outside the user VA:
    * the zero and scratch pages at 4 GiB, the two pieces of the compact
    * window around the first driver range, the data window below the
    * runtime graph, the window above it, and the USC window. */
   CHECK(plan.count == 6 && plan.outside_count == 0);
   const struct agx_d3dkmt_va_range want[6] = {
      {AGX_ZERO_PAGE_ADDRESS, UINT64_C(0x20000)},
      {UINT64_C(0x1000000000), UINT64_C(0x2000000)},
      {UINT64_C(0x1080000000), UINT64_C(0x80000000)},
      {UINT64_C(0x4000000000), UINT64_C(0x3000000000)},
      {UINT64_C(0x7100000000), UINT64_C(0xf00000000)},
      {J715_USC_BASE, AGX_M5_SHADER_SIZE},
   };
   uint64_t previous_end = 0;
   for (uint32_t i = 0; i < plan.count && i < 6; ++i) {
      const uint64_t b = plan.ranges[i].base, s = plan.ranges[i].size;
      CHECK(b == want[i].base && s == want[i].size);
      CHECK(b >= previous_end);
      previous_end = b + s;
      CHECK(!touches_driver_range(b, s));
      CHECK(!overlaps(b, b + s, kernel_start, kernel_end));
      CHECK(b % AGX_D3DKMT_RESERVATION_GRANULARITY == 0 &&
            s % AGX_D3DKMT_RESERVATION_GRANULARITY == 0);
      CHECK(agxw_va_layout_range_is_user(&policy.layout, b, s));
      /* The KMD's own admission for the same range. */
      CHECK(agxw_profile_user_range(j715, b, s));
   }
   /* A kernel range that would overlap a binding window is refused. */
   CHECK(agx_d3dkmt_plan_native_agx3_vm(&policy.layout, kmd.vm_start,
                                        kmd.vm_end, J715_USC_BASE,
                                        UINT64_C(0x4000000000),
                                        UINT64_C(0x4800000000),
                                        &plan) == AGX_D3DKMT_ERR_INVAL);

   /* 5. Queue contexts: the USC window at 2^40, for the winsys's VA-interlock
    * context and for a Honeykrisp queue, as the winsys pre-checks them and as
    * the KMD's CreateContext admits them for profile 23. */
   policy.usc_base = J715_USC_BASE;
   policy.usc_size = AGX_D3DKMT_USC_SIZE;
   const struct agxw_context_private interlock = {
      .version = AGXW_CONTEXT_PRIVATE_VERSION,
      .struct_size = sizeof(interlock),
      .priority = AGXW_PRIORITY_MEDIUM,
      .flags = AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK,
      .usc_exec_base = J715_USC_BASE,
   };
   const struct agxw_context_private queue = {
      .version = AGXW_CONTEXT_PRIVATE_VERSION,
      .struct_size = sizeof(queue),
      .priority = AGXW_PRIORITY_MEDIUM,
      .usc_exec_base = J715_USC_BASE,
   };
   CHECK(agxw_context_private_validate_layout(&interlock, sizeof(interlock),
                                              policy.usc_base, policy.usc_size,
                                              &policy.layout) == 0);
   CHECK(agxw_context_private_validate_layout(&queue, sizeof(queue),
                                              policy.usc_base, policy.usc_size,
                                              &policy.layout) == 0);
   CHECK(agxw_profile_context_private_validate(j715, &interlock,
                                               sizeof(interlock)) == 0);
   CHECK(agxw_profile_context_private_validate(j715, &queue, sizeof(queue)) == 0);
   {
      /* Profile 23 refuses any other USC base: AuroraD3D12's 42-bit exec
       * base, the window above, and 2^41. */
      const uint64_t others[3] = {UINT64_C(0x4c00000000),
                                  J715_USC_BASE + AGX_M5_SHADER_SIZE,
                                  UINT64_C(1) << 41};
      for (unsigned i = 0; i < 3; ++i) {
         struct agxw_context_private c = queue;
         c.usc_exec_base = others[i];
         CHECK(agxw_profile_context_private_validate(j715, &c, sizeof(c)) != 0);
      }
   }

   /* 6. Binds through the production policy. */
   struct agx_d3dkmt_policy bind_policy;
   CHECK(agx_d3dkmt_bind_policy(J715_USC_BASE, &policy, &bind_policy) ==
         AGX_D3DKMT_OK);
   /* The device-open zero (64 KiB, READ) and scratch (16 KiB, READ|WRITE)
    * pages; a shader BO in the upper half of the USC window (the standalone
    * device's USC heap, agx_open_device on _WIN32); a main-heap buffer; a
    * write-only buffer; a single-page sparse scratch bind (hk_bind_scratch). */
   const uint64_t shader_bo = J715_USC_BASE + UINT64_C(0x80000000);
   const uint64_t buffer_bo = UINT64_C(0x5000000000);
   const uint64_t wonly_bo = UINT64_C(0x5000100000);
   const uint64_t sparse_bo = UINT64_C(0x5800000000);
   const struct agx_d3dkmt_bind binds[6] = {
      {.flags = AGX_D3DKMT_BIND_READ, .kmt_handle = 0x40000001u,
       .range = AGX_ZERO_PAGE_SIZE, .addr = AGX_ZERO_PAGE_ADDRESS},
      {.flags = AGX_D3DKMT_BIND_READ | AGX_D3DKMT_BIND_WRITE,
       .kmt_handle = 0x40000002u, .range = UINT64_C(0x4000),
       .addr = AGX_SCRATCH_PAGE_ADDRESS},
      {.flags = AGX_D3DKMT_BIND_READ, .kmt_handle = 0x40000041u,
       .range = UINT64_C(0x10000), .addr = shader_bo},
      {.flags = AGX_D3DKMT_BIND_READ | AGX_D3DKMT_BIND_WRITE,
       .kmt_handle = 0x40000042u, .range = UINT64_C(0x10000),
       .addr = buffer_bo},
      {.flags = AGX_D3DKMT_BIND_WRITE, .kmt_handle = 0x40000043u,
       .range = UINT64_C(0x8000), .addr = wonly_bo},
      {.flags = AGX_D3DKMT_BIND_READ | AGX_D3DKMT_BIND_WRITE |
                AGX_D3DKMT_BIND_SINGLE_PAGE,
       .kmt_handle = 0x40000044u, .range = UINT64_C(0x400000),
       .addr = sparse_bo},
   };
   struct agx_kmt_updategpuva_op ops[8];
   uint32_t nops = 0;
   CHECK(agx_d3dkmt_translate_binds(binds, 6, &bind_policy, ops, 8, &nops) ==
         AGX_D3DKMT_OK && nops == 6);
   CHECK(agx_d3dkmt_validate_translated_binds(binds, 6, &bind_policy, ops,
                                              nops) == AGX_D3DKMT_OK);
   for (uint32_t i = 0; i < nops && i < 6; ++i) {
      const uint64_t b = ops[i].MapProtect.BaseAddress;
      const uint64_t s = ops[i].MapProtect.SizeInBytes;
      CHECK(ops[i].OperationType == AGX_KMT_UPDATEGPUVA_MAP_PROTECT);
      /* Inside a planned reservation, user VA to the KMD, and a driver
       * protection the KMD's validator accepts for a map. */
      int inside = 0;
      for (uint32_t r = 0; r < 6; ++r)
         inside |= b >= want[r].base && b + s <= want[r].base + want[r].size;
      CHECK(inside);
      CHECK(agxw_profile_user_range(j715, b, s));
      CHECK(agxw_va_protection_validate(ops[i].MapProtect.DriverProtection, b,
                                        s, 1) == 0);
   }
   /* The shader window maps read+execute, never writable (VidMm's W^X). */
   CHECK((ops[2].MapProtect.Protection.Value & AGX_KMT_GPUVA_PROT_EXECUTE) &&
         !(ops[2].MapProtect.Protection.Value & AGX_KMT_GPUVA_PROT_WRITE) &&
         (ops[2].MapProtect.DriverProtection & AGXW_VAPROT_USC));
   CHECK(!(ops[3].MapProtect.Protection.Value & AGX_KMT_GPUVA_PROT_EXECUTE) &&
         (ops[3].MapProtect.Protection.Value & AGX_KMT_GPUVA_PROT_WRITE) &&
         ops[3].MapProtect.DriverProtection == 0);
   CHECK(ops[4].MapProtect.DriverProtection == AGXW_VAPROT_WRITE_ONLY);
   CHECK(ops[5].MapProtect.DriverProtection == AGXW_VAPROT_SINGLE_PAGE &&
         ops[5].MapProtect.AllocationSizeInBytes == AGXW_PAGE_SIZE);
   {
      /* A bind into either J715 driver range is refused, at either end. */
      const uint64_t inside_driver[4] = {
         driver_ranges[0][0], driver_ranges[0][1] - UINT64_C(0x4000),
         driver_ranges[1][0], driver_ranges[1][1] - UINT64_C(0x4000),
      };
      for (unsigned i = 0; i < 4; ++i) {
         const struct agx_d3dkmt_bind bad = {
            .flags = AGX_D3DKMT_BIND_READ, .kmt_handle = 0x40000050u + i,
            .range = UINT64_C(0x4000), .addr = inside_driver[i]};
         uint32_t n = 0;
         CHECK(agx_d3dkmt_translate_binds(&bad, 1, &bind_policy, ops, 8, &n) ==
               AGX_D3DKMT_ERR_INVAL);
      }
   }

   /* 7. A submit whose read set names the zero page, a main-heap buffer and
    * a USC-window buffer: built and validated as d3dkmt_submit() does
    * (version 3: with a v5 identity the winsys never sends v6), then
    * admitted by the KMD's profile validator. */
   struct {
      struct agxw_submit_private_v3 header;
      struct agxw_submit_read_range ranges[4];
   } submit;
   memset(&submit, 0, sizeof(submit));
   uint32_t count = 0;
   CHECK(agx_d3dkmt_read_range_add_layout(&policy.layout, submit.ranges,
                                          &count, 4, AGX_ZERO_PAGE_ADDRESS,
                                          AGX_ZERO_PAGE_SIZE) == AGX_D3DKMT_OK);
   CHECK(agx_d3dkmt_read_range_add_layout(&policy.layout, submit.ranges,
                                          &count, 4, buffer_bo,
                                          UINT64_C(0x10000)) == AGX_D3DKMT_OK);
   CHECK(agx_d3dkmt_read_range_add_layout(&policy.layout, submit.ranges,
                                          &count, 4, shader_bo,
                                          UINT64_C(0x10000)) == AGX_D3DKMT_OK);
   CHECK(count == 3);
   submit.header.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V3;
   submit.header.base.struct_size = sizeof(submit.header);
   submit.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
   submit.header.read_range_count = count;
   const uint32_t size =
      (uint32_t)(sizeof(submit.header) + count * sizeof(submit.ranges[0]));
   CHECK(agxw_submit_private_validate_layout(&submit.header.base, size,
                                             &policy.layout) == 0);
   CHECK(agxw_profile_submit_private_validate(j715, &submit.header.base,
                                              size) == 0);
   /* The 39-bit G14 validator refuses the same record: profile 23 must be
    * the one that admits it. */
   CHECK(agxw_submit_private_validate(&submit.header.base, size) != 0);
   /* The driver ranges never appear in a valid read set, and the KMD refuses
    * a record that names one anyway. */
   for (unsigned i = 0; i < 2; ++i) {
      uint32_t c2 = count;
      struct agxw_submit_read_range tmp[4];
      memcpy(tmp, submit.ranges, sizeof(tmp));
      CHECK(agx_d3dkmt_read_range_add_layout(&policy.layout, tmp, &c2, 4,
                                             driver_ranges[i][0],
                                             UINT64_C(0x4000)) ==
            AGX_D3DKMT_ERR_INVAL);
   }
   {
      struct {
         struct agxw_submit_private_v3 header;
         struct agxw_submit_read_range ranges[2];
      } bad;
      memset(&bad, 0, sizeof(bad));
      bad.header.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V3;
      bad.header.base.struct_size = sizeof(bad.header);
      bad.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
      bad.header.read_range_count = 2;
      bad.ranges[0].gpu_va = buffer_bo;
      bad.ranges[0].length = UINT64_C(0x10000);
      bad.ranges[1].gpu_va = driver_ranges[1][0];
      bad.ranges[1].length = UINT64_C(0x4000);
      CHECK(agxw_profile_submit_private_validate(j715, &bad.header.base,
                                                 (uint32_t)sizeof(bad)) != 0);
      /* No read set (the flag clear) is refused too. */
      bad.header.base.flags = 0;
      bad.header.read_range_count = 1;
      CHECK(agxw_profile_submit_private_validate(
               j715, &bad.header.base,
               (uint32_t)(sizeof(bad.header) + sizeof(bad.ranges[0]))) != 0);
   }

   /* 8. Submit private v6, as the identity offers it since G5. With
    * submit_private_max_version 6 the winsys turns the primary-write contract
    * on (agx_d3dkmt_identity_is_unified_v6: generation 13 or later and
    * version 6 or later), and every submit is a v6 record whose write vector
    * declares every GPU write the CPU or another device may observe
    * (agxw_agreement.h, section 2), not only primaries: J715 has none. */
   {
      struct agxw_adapter_identity blob6 = blob, id6;
      struct agx_d3dkmt_policy p6;
      blob6.submit_private_max_version = AGXW_SUBMIT_PRIVATE_VERSION_V6;
      CHECK(agx_d3dkmt_parse_identity(&blob6, sizeof(blob6), &p6, &id6) ==
            AGX_D3DKMT_OK);
      CHECK(id6.gpu_generation >= 13u &&
            id6.submit_private_max_version >= AGXW_AGREE_SUBMIT_VERSION);
      /* Still no DIRECT_WB_CLEAN: Mesa keeps InvalidateCache for its
       * WRITEBACK BOs under v6 as under v3. */
      CHECK((id6.features & AGXW_IDENTITY_FEAT_DIRECT_WB_CLEAN) == 0);

      /* vkcompute's buffers (gpu/vktests/vkcompute.c): hostIn and hostOut
       * mapped (memory type 1), devIn and devOut device-local and never
       * mapped, the shader in the USC window; and a shareable resource of the
       * D3D11 bridge (a DXVK image or buffer). */
      static const struct {
         uint32_t flags;
         bool cpu_mapped;
         uint64_t va, size;
      } bos[] = {
         {0, true, UINT64_C(0x5000000000), UINT64_C(0x10000)},
         {0, true, UINT64_C(0x5000040000), UINT64_C(0x10000)},
         {AGX_D3DKMT_BO_NO_CPU_MAP, false, UINT64_C(0x5100000000), UINT64_C(0x10000)},
         {AGX_D3DKMT_BO_NO_CPU_MAP, false, UINT64_C(0x5100040000), UINT64_C(0x10000)},
         {AGX_D3DKMT_BO_EXEC | AGX_D3DKMT_BO_READONLY, true,
          J715_USC_BASE + UINT64_C(0x80000000), UINT64_C(0x10000)},
         {AGX_D3DKMT_BO_SHAREABLE, false, UINT64_C(0x5200000000), UINT64_C(0x40000)},
      };
      const uint32_t nbos = (uint32_t)(sizeof(bos) / sizeof(bos[0]));
      struct agxw_submit_read_range reads[8];
      uint32_t nreads = 0;
      struct agx_primary_write_set writes;
      static struct hk_v6_record rec;
      uint32_t size;

      /* The read set under the contract: the shareable BO, plus hostIn's
       * range the CPU wrote (a tracked CPU write). */
      for (uint32_t i = 0; i < nbos; ++i) {
         const bool shared = (bos[i].flags & AGX_D3DKMT_BO_SHAREABLE) != 0;
         if (agx_d3dkmt_read_set_names_bo(true, bos[i].cpu_mapped, shared))
            CHECK(agx_d3dkmt_read_range_add_layout(&policy.layout, reads, &nreads,
                                                   8, bos[i].va, bos[i].size) ==
                  AGX_D3DKMT_OK);
      }
      CHECK(nreads == 1);
      CHECK(agx_d3dkmt_read_range_add_layout(&policy.layout, reads, &nreads, 8,
                                             bos[0].va, bos[0].size) ==
            AGX_D3DKMT_OK && nreads == 2);

      /* A compute outside a transfer scope (vkcompute's dispatch, the D3D
       * probes' compute): the conservative set, every CPU-visible or shared
       * writable BO (agx_device_d3dkmt.c), never the private, executable or
       * read-only ones. */
      memset(&writes, 0, sizeof(writes));
      writes.conservative_primaries = true;
      for (uint32_t i = 0; i < nbos; ++i) {
         if (agx_d3dkmt_bo_is_conservative_writable(&policy, bos[i].flags,
                                                    bos[i].cpu_mapped, bos[i].va,
                                                    bos[i].size))
            agx_primary_write_add(&writes, bos[i].va, bos[i].size);
      }
      CHECK(!writes.incomplete && writes.count == 3 &&
            writes.ranges[0].address == bos[0].va &&
            writes.ranges[1].address == bos[1].va &&
            writes.ranges[2].address == bos[5].va);
      size = hk_v6_record(&rec, reads, nreads, &writes);
      CHECK(size == 32u + 5u * 16u);
      CHECK(agxw_submit_private_validate_layout(&rec.header.base, size,
                                                &policy.layout) == 0);
      CHECK(agxw_profile_submit_private_validate(j715, &rec.header.base, size) == 0);

      /* A render into a CPU-mappable LINEAR target (vkcube --linear): the
       * attachment is declared. */
      memset(&writes, 0, sizeof(writes));
      agx_primary_write_add(&writes, UINT64_C(0x5300000000), UINT64_C(0x40000));
      size = hk_v6_record(&rec, reads, nreads, &writes);
      CHECK(writes.count == 1 &&
            agxw_submit_private_validate_layout(&rec.header.base, size,
                                                &policy.layout) == 0);
      CHECK(agxw_profile_submit_private_validate(j715, &rec.header.base, size) == 0);

      /* A deferred-clear fill (vkladder's clear-only pass): the whole image,
       * private or not, at a byte offset Mesa widens to 16 KiB pages. */
      memset(&writes, 0, sizeof(writes));
      agx_primary_write_add(&writes, bos[2].va + 0x100u, UINT64_C(0x8000));
      size = hk_v6_record(&rec, reads, 0, &writes);
      CHECK(writes.count == 1 && writes.ranges[0].address == bos[2].va &&
            writes.ranges[0].size == UINT64_C(0xc000));
      CHECK(agxw_submit_private_validate_layout(&rec.header.base, size,
                                                &policy.layout) == 0);
      CHECK(agxw_profile_submit_private_validate(j715, &rec.header.base, size) == 0);

      /* The most a write set holds: 20 ranges. */
      memset(&writes, 0, sizeof(writes));
      for (uint32_t i = 0; i < AGX_PRIMARY_WRITE_RANGES; ++i)
         agx_primary_write_add(&writes, UINT64_C(0x5400000000) + i * UINT64_C(0x80000),
                               UINT64_C(0x40000));
      CHECK(!writes.incomplete && writes.count == AGXW_MAX_PRIMARY_WRITE_RANGES);
      size = hk_v6_record(&rec, reads, nreads, &writes);
      CHECK(agxw_submit_private_validate_layout(&rec.header.base, size,
                                                &policy.layout) == 0);
      CHECK(agxw_profile_submit_private_validate(j715, &rec.header.base, size) == 0);
      /* A 21st does not fit Mesa's set: the command is never submitted. */
      agx_primary_write_add(&writes, UINT64_C(0x5500000000), UINT64_C(0x4000));
      CHECK(writes.incomplete);

      /* Never into either driver range: Mesa's check and profile 23's agree. */
      for (unsigned i = 0; i < 2; ++i) {
         memset(&writes, 0, sizeof(writes));
         agx_primary_write_add(&writes, driver_ranges[i][0], UINT64_C(0x4000));
         size = hk_v6_record(&rec, reads, nreads, &writes);
         CHECK(agxw_submit_private_validate_layout(&rec.header.base, size,
                                                   &policy.layout) != 0);
         CHECK(agxw_profile_submit_private_validate(j715, &rec.header.base,
                                                    size) != 0);
      }
   }

   if (failures) {
      fprintf(stderr, "hk-j715-params: %d/%d checks FAILED\n", failures,
              checks);
      return 1;
   }
   printf("hk-j715-params: %d checks passed\n", checks);
   return 0;
}
