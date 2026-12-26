/* SPDX-License-Identifier: MIT */
/*
 * The Mesa half of the J715 params test (HkJ715ParamsTests.c): Mesa's own
 * chip admission (src/aurora/lib/agx_chip.c) run on a GET_PARAMS reply, as
 * agx_open_device() runs it. Kept in its own translation unit because Mesa's
 * agx_chip.h and asahi_drm.h are not -Wpedantic clean; the test itself is
 * built with the runner's strict flags and sees only this interface.
 */
#ifndef HK_J715_CHIP_ADMISSION_H
#define HK_J715_CHIP_ADMISSION_H

#include <stddef.h>
#include <stdint.h>

struct hk_j715_chip_report {
   int chip_is_g16g;      /* agx_chip_from_params() == AGX_CHIP_G16G */
   int driver_supported;  /* agx_params_driver_supported(): the M4 row */
   int codegen_supported; /* agx_chip_codegen_supported() */
   int native_agx3;       /* agx_chip_native_agx3(): the native-AGX3 VM plan */
   int m5;                /* agx_params_m5_supported() */
   int g18g_bringup;      /* agx_params_g18g_bringup_supported() */
   int g17_guard;         /* the winsys's m5_guard_required for this chip */
   int abi_gate_applies;  /* agx_open_device()'s native-ABI gate (G15G only) */
};

/* The bytes are the escape payload (at least 616); they are copied into a
 * zeroed struct drm_asahi_params_global as the winsys's GET_PARAMS cache is.
 * Returns 0, or -1 for a short buffer. */
int hk_j715_chip_report(const void *params, size_t size,
                        struct hk_j715_chip_report *out);

/* 1 when Mesa's struct drm_asahi_params_global (uw include/drm-uapi) has every
 * field of the 616-byte prefix at the offset and width of the KMD's
 * struct agxw_g17_params_global; 0 otherwise. */
int hk_j715_params_layout_matches(void);

#endif
