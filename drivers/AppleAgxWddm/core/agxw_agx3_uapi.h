/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G17_UAPI_H
#define AGXW_G17_UAPI_H
/*
 * The J813 (M5, G17) render command: struct drm_asahi_cmd_render as the
 * J813 Linux kernel defines it (aurora-silicon/linux e50ba38,
 * include/uapi/drm/asahi_drm.h:1496). The first 240 bytes are the upstream
 * command the J414s path already mirrors (ntasi_kmd_uapi_cmd_render); M5
 * appends the program resource-word high halves, the fragment end-timestamp
 * copies, prior-command pointers and two ray-query stages. Offsets below were
 * printed from that header (sizeof 448).
 *
 * Mesa cd05d39 names the 320-byte prefix drm_asahi_cmd_render, the 336-byte
 * one drm_asahi_cmd_render_with_prior and this whole struct
 * drm_asahi_cmd_render_with_ray_query; on M5 it sends 320 bytes. The
 * translator (agxw_g17_parse_render_command) parses exactly this layout and
 * admits it; the loader below only copies and must not stand in for it.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "kmd_uapi.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* enum drm_asahi_cmd_type auxiliary software commands (asahi_drm.h:1020-1023). */
#define AGXW_G17_UAPI_CMD_SET_RENDER_RESOURCES 5u
#define AGXW_G17_UAPI_CMD_SET_COMPUTE_RESOURCES 6u

/* struct drm_asahi_render_program (asahi_drm.h:1233, 40 bytes). */
struct agxw_g17_uapi_render_program {
    uint32_t stage;
    uint32_t primary_bytes;
    uint32_t secondary_bytes;
    uint32_t linked_bytes;
    uint32_t minimum_primary_bytes;
    uint32_t auxiliary_count;
    uint32_t threadgroup_bytes;
    uint32_t imageblock_bytes;
    uint32_t multisample_bytes;
    uint32_t flags;
};

_Static_assert(sizeof(struct agxw_g17_uapi_render_program) == 40u, "render_program size");

/* struct drm_asahi_compute_program (asahi_drm.h:1209, 28 bytes). */
struct agxw_g17_uapi_compute_program {
    uint32_t primary_bytes;
    uint32_t secondary_bytes;
    uint32_t linked_bytes;
    uint32_t minimum_primary_bytes;
    uint32_t threadgroup_bytes;
    uint32_t threads;
    uint32_t flags;
};

_Static_assert(sizeof(struct agxw_g17_uapi_compute_program) == 28u, "compute_program size");

/* enum drm_asahi_render_flags (asahi_drm.h:1186-1261) */
#define AGXW_G17_RENDER_VERTEX_SCRATCH (1u << 0)
#define AGXW_G17_RENDER_PROCESS_EMPTY_TILES (1u << 1)
#define AGXW_G17_RENDER_NO_VERTEX_CLUSTERING (1u << 2)
#define AGXW_G17_RENDER_RSRC_SPEC_HI (1u << 4)
#define AGXW_G17_RENDER_FRAGMENT_DEPENDENCY (1u << 5)
#define AGXW_G17_RENDER_FRAGMENT_DEPENDENCY_COMPUTE (1u << 6)
#define AGXW_G17_RENDER_CACHED_PROGRAM_PROBE (1u << 7)
#define AGXW_G17_RENDER_DBIAS_IS_INT (1u << 18)
#define AGXW_G17_RENDER_FEW_PRIMITIVES (1u << 19)
#define AGXW_G17_RENDER_FRAGMENT_BARRIERS (1u << 20)

/* struct drm_asahi_render_ray_query_stage (asahi_drm.h:1438) */
struct agxw_g17_uapi_ray_query_stage {
    uint64_t scs_layout;
    uint32_t intersection_aux;
    uint32_t intersection_pad;
    uint64_t intersection_pool;
    uint64_t intersection_pool_bytes;
    uint32_t intersection_first;
    uint32_t intersection_count;
    uint64_t intersection_default;
    uint64_t intersection_default_control;
};

struct agxw_g17_uapi_cmd_render {
    struct ntasi_kmd_uapi_cmd_render base;
    uint32_t bg_eot_rsrc_spec_hi;
    uint32_t bg_eot_partial_rsrc_spec_hi;
    uint32_t bg_rsrc_spec_hi;
    uint32_t bg_partial_rsrc_spec_hi;
    struct ntasi_kmd_uapi_timestamp ts_frag_end_copies[8];
    uint64_t prior_vdm;
    uint64_t prior_cdm;
    struct agxw_g17_uapi_ray_query_stage ray_query[2];
};

/* The Linux offsets (printed from asahi_drm.h e50ba38). */
_Static_assert(sizeof(struct agxw_g17_uapi_ray_query_stage) == 56, "ray query stage");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, vdm_ctrl_stream_base) == 8, "vdm");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, isp_scissor_base) == 48, "scissor");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, depth) == 72, "depth");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, stencil) == 96, "stencil");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, zls_ctrl) == 120, "zls_ctrl");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ppp_multisamplectl) == 128, "msctl");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, sampler_heap) == 136, "sampler_heap");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ppp_ctrl) == 144, "ppp_ctrl");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, width_px) == 148, "width");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, utile_width_px) == 156, "utile");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, isp_merge_upper_x) == 160, "merge x");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, bg) == 168, "bg");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, eot) == 176, "eot");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, partial_bg) == 184, "partial bg");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, partial_eot) == 192, "partial eot");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, isp_bgobjdepth) == 200, "bgobjdepth");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, isp_bgobjvals) == 204, "bgobjvals");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ts_vtx) == 208, "ts_vtx");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ts_frag) == 224, "ts_frag");
_Static_assert(sizeof(struct ntasi_kmd_uapi_cmd_render) == 240, "upstream render");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, bg_eot_rsrc_spec_hi) == 240, "eot hi");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, bg_eot_partial_rsrc_spec_hi) == 244, "peot hi");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, bg_rsrc_spec_hi) == 248, "bg hi");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, bg_partial_rsrc_spec_hi) == 252, "pbg hi");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, ts_frag_end_copies) == 256, "ts copies");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, prior_vdm) == 320, "prior vdm");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, prior_cdm) == 328, "prior cdm");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, ray_query) == 336, "ray query");
_Static_assert(sizeof(struct agxw_g17_uapi_cmd_render) == 448, "M5 render");

/* Load a payload of `bytes` into `out`: missing tail reads as zero, an
 * unknown longer tail is ignored. */
static inline void agxw_g17_uapi_render_load(struct agxw_g17_uapi_cmd_render *out,
                                             const void *payload, size_t bytes)
{
    memset(out, 0, sizeof(*out));
    memcpy(out, payload, bytes < sizeof(*out) ? bytes : sizeof(*out));
}

#if defined(__cplusplus)
}
#endif
#endif
