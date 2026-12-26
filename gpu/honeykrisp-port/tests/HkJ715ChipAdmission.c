/* SPDX-License-Identifier: MIT */
/*
 * The Mesa half of the J715 params test: see HkJ715ChipAdmission.h. Built
 * with src/aurora/lib/agx_chip.c of the Mesa under test (unified-windows), by
 * run-host-tests.sh.
 */
#include "HkJ715ChipAdmission.h"

#include <string.h>

#include "agx_chip.h"
#include "agxw_agx3_params.h"

#define SAME_FIELD(f)                                                          \
   (offsetof(struct drm_asahi_params_global, f) ==                             \
       offsetof(struct agxw_g17_params_global, f) &&                           \
    sizeof(((struct drm_asahi_params_global *)0)->f) ==                        \
       sizeof(((struct agxw_g17_params_global *)0)->f))

int
hk_j715_params_layout_matches(void)
{
   return SAME_FIELD(features) && SAME_FIELD(gpu_generation) &&
          SAME_FIELD(gpu_variant) && SAME_FIELD(gpu_revision) &&
          SAME_FIELD(chip_id) && SAME_FIELD(num_dies) &&
          SAME_FIELD(num_clusters_total) &&
          SAME_FIELD(num_cores_per_cluster) &&
          SAME_FIELD(max_frequency_khz) && SAME_FIELD(core_masks) &&
          SAME_FIELD(vm_start) && SAME_FIELD(vm_end) &&
          SAME_FIELD(vm_kernel_min_size) &&
          SAME_FIELD(max_commands_per_submission) &&
          SAME_FIELD(max_attachments) &&
          SAME_FIELD(command_timestamp_frequency_hz) &&
          SAME_FIELD(usc_generation) && SAME_FIELD(gpu_hal_generation) &&
          SAME_FIELD(memory_limit) && SAME_FIELD(client_memory_limit) &&
          sizeof(struct agxw_g17_params_global) <=
             sizeof(struct drm_asahi_params_global);
}

int
hk_j715_chip_report(const void *params, size_t size,
                    struct hk_j715_chip_report *out)
{
   struct drm_asahi_params_global p;

   if (params == NULL || out == NULL ||
       size < sizeof(struct agxw_g17_params_global))
      return -1;
   memset(&p, 0, sizeof(p));
   memcpy(&p, params,
          size < sizeof(p) ? size : sizeof(p));

   const enum agx_chip chip = agx_chip_from_params(&p);
   memset(out, 0, sizeof(*out));
   out->chip_is_g16g = chip == AGX_CHIP_G16G;
   out->driver_supported = agx_params_driver_supported(&p);
   out->codegen_supported = agx_chip_codegen_supported(chip);
   out->native_agx3 = agx_chip_native_agx3(chip);
   out->m5 = agx_params_m5_supported(&p);
   out->g18g_bringup = agx_params_g18g_bringup_supported(&p);
   /* agx_device_d3dkmt.c: ws->m5_guard_required. */
   out->g17_guard = agx_chip_g17_m5(chip) || chip == AGX_CHIP_G18G;
   /* agx_open_device() refuses an incompatible native kernel ABI for G15G
    * only; for any other chip this gate never runs. */
   out->abi_gate_applies = chip == AGX_CHIP_G15G;
   return 0;
}
