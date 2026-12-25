/* SPDX-License-Identifier: MIT */
/*
 * Repeatable Multi-GPU End-to-End Verification Harness for Unified Apple Silicon
 * AGX WDDM (M1..M6 & A18 Pro — all 21 profiles across all 5 firmware engines
 * + explicit T6032 M3 Ultra refusal + Mesa D3DKMT / agx_chip integration).
 *
 * Links and executes the REAL C implementations from:
 *   - Glass/drivers/AppleAgxWddm/core/agxw_*.c
 *   - Glass/drivers/AppleAgxGpu/cores/agx-uat-core/agx_uat.c
 *   - mesa/src/asahi/lib/{agx_chip.c,agx_d3dkmt_core.c,agx_va_runtime_hole.c}
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_profile.h"
#include "agxw_contract.h"
#include "agxw_agx3_boot.h"
#include "agxw_agx3_graph.h"
#include "agxw_agx3_job.h"
#include "agxw_agx3_params.h"
#include "agxw_agx3_translate.h"
#include "agxw_g14_v27_2_abi.h"
#include "agxw_g14_v27_2_boot.h"
#include "agxw_g15_boot.h"
#include "agxw_g16x_boot.h"
#include "agxw_g16x_job.h"
#include "agxw_unified_resources.h"
#include "kmd_uapi.h"

/* Mesa headers (real upstream chip & D3DKMT validation) */
#include "drm-uapi/asahi_drm.h"
#include "agx_chip.h"
#include "agx_d3dkmt_core.h"

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define SIM_PAGE UINT64_C(0x4000)
#define SIM_MAX_ALLOCS 2048u
#define SIM_MBOX_DEPTH 128u

static void st32_le(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0] = (uint8_t)(v & 0xffu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xffu);
    p[off + 2] = (uint8_t)((v >> 16) & 0xffu);
    p[off + 3] = (uint8_t)((v >> 24) & 0xffu);
}

static void st64_le(uint8_t *p, size_t off, uint64_t v)
{
    st32_le(p, off, (uint32_t)v);
    st32_le(p, off + 4u, (uint32_t)(v >> 32));
}

static uint32_t ld32_le(const uint8_t *p, size_t off)
{
    return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) |
           ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
}

static uint64_t ld64_le(const uint8_t *p, size_t off)
{
    return (uint64_t)ld32_le(p, off) | ((uint64_t)ld32_le(p, off + 4u) << 32);
}

/* ============================================================================
 * Suite 1: Complete 21-Profile + T6032 Refusal Matrix (Glass -> Mesa)
 * ============================================================================ */

struct profile_expect {
    const char *label;
    uint32_t profile_id;
    uint32_t id_version;
    uint32_t id_counts_1;
    uint32_t core_masks[3];
    uint32_t expect_chip_id;
    uint32_t expect_gen;
    uint32_t expect_variant;
    uint32_t expect_hal;
    enum agx_chip expect_mesa_chip;
    int expect_single_asc;
    int expect_42bit;
    int expect_m5_vm;
    int expect_native_agx3_vm;
};

static const struct profile_expect kAllProfiles[] = {
    /* M1 family (G13, 39-bit) */
    {"J313 M1 G13G",        AGXW_PROFILE_J313,       0x04021100u, 0x00010108u, {0xffu, 0u, 0u},
     0x8103u, 13u, 'G', 0u,   AGX_CHIP_G13G, 1, 0, 0, 0},
    {"T6000 M1 Pro G13S",   AGXW_PROFILE_T6000_V27,  0x04031000u, 0x00010208u, {0xffffu, 0u, 0u},
     0x6000u, 13u, 'S', 0u,   AGX_CHIP_G13X, 1, 0, 0, 0},
    {"T6001 M1 Max G13C",   AGXW_PROFILE_T6001,      0x04041000u, 0x00010408u, {0xffffffffu, 0u, 0u},
     0x6001u, 13u, 'C', 0u,   AGX_CHIP_G13X, 1, 0, 0, 0},
    {"T6002 M1 Ultra G13D", AGXW_PROFILE_T6002,      0x04041000u, 0x00020408u, {0xffffffffu, 0xffffffffu, 0u},
     0x6002u, 13u, 'D', 0u,   AGX_CHIP_G13X, 1, 0, 0, 0},

    /* M2 family (G14, 39-bit) */
    {"T8112 M2 G14G",       AGXW_PROFILE_T8112,      0x05021000u, 0x0001010au, {0x3ffu, 0u, 0u},
     0x8112u, 14u, 'G', 0u,   AGX_CHIP_G14G, 1, 0, 0, 0},
    {"T6020 M2 Pro G14S",   AGXW_PROFILE_T6020,      0x06031000u, 0x0001020au, {0xfffffu, 0u, 0u},
     0x6020u, 14u, 'S', 0u,   AGX_CHIP_G14X, 1, 0, 0, 0},
    {"T6021 M2 Max G14C",   AGXW_PROFILE_T6021,      0x06041000u, 0x0001040au, {0xffffffffu, 0xffu, 0u},
     0x6021u, 14u, 'C', 0u,   AGX_CHIP_G14X, 1, 0, 0, 0},
    {"T6022 M2 Ultra G14D", AGXW_PROFILE_T6022,      0x06041000u, 0x0002040au, {0xffffffffu, 0xffffffffu, 0xffffu},
     0x6022u, 14u, 'D', 0u,   AGX_CHIP_G14X, 1, 0, 0, 0},

    /* M3 family (G15, 42-bit native AGX3 — T6032 M3 Ultra refused!) */
    {"T8122 M3 G15G",       AGXW_PROFILE_T8122,      0x07021000u, 0x00010100u, {0x3ffu, 0u, 0u},
     0x8122u, 15u, 'G', 0u,   AGX_CHIP_G15G, 1, 1, 0, 1},
    {"T6030 M3 Pro G15S",   AGXW_PROFILE_T6030,      0x07031000u, 0x00110209u, {0xfffffu, 0u, 0u},
     0x6030u, 15u, 'S', 0u,   AGX_CHIP_G15S, 1, 1, 0, 1},
    {"J516c M3 Max G15C",   AGXW_PROFILE_J516C,      0x07041000u, 0x0001040au, {0xffffffffu, 0xffu, 0u},
     0x6031u, 15u, 'C', 0u,   AGX_CHIP_G15C, 1, 1, 0, 1},

    /* M4 family (G16 -> G16G / G17P HAL200, 42-bit native AGX3) */
    {"T8132 M4 G16G",       AGXW_PROFILE_T8132,      0x0a021000u, 0x0001010au, {0x3ffu, 0u, 0u},
     0x8132u, 16u, 'G', 200u, AGX_CHIP_G16G, 1, 1, 0, 1},
    {"T6040 M4 Pro G16S",   AGXW_PROFILE_T6040,      0x0a031000u, 0x0001020au, {0xfffffu, 0u, 0u},
     0x6040u, 16u, 'S', 200u, AGX_CHIP_G17P, 1, 1, 0, 1},
    {"T6041 M4 Max G16C",   AGXW_PROFILE_T6041,      0x0a041000u, 0x0001040au, {0xffffffffu, 0xffu, 0u},
     0x6041u, 16u, 'C', 200u, AGX_CHIP_G17P, 1, 1, 0, 1},

    /* A18 Pro (G17P HAL200, 42-bit dual-ASC native AGX3: family 0x0a, variant 0x00) */
    {"T8140 A18 Pro G17P",  AGXW_PROFILE_T8140,      0x0a001000u, 0x00010106u, {0x3fu, 0u, 0u},
     0x8140u, 17u, 'P', 200u, AGX_CHIP_G17P, 0, 1, 0, 1},

    /* M5 family (G17 HAL300, 42-bit dual-ASC M5) */
    {"J813 M5 Air G17G",    AGXW_PROFILE_J813,       0x0b021000u, 0x0001010au, {0x3ffu, 0u, 0u},
     0x8142u, 17u, 'G', 300u, AGX_CHIP_G17G, 0, 1, 1, 0},
    {"J704 M5 MBP G17G",    AGXW_PROFILE_J704,       0x0b021000u, 0x0001010au, {0x3ffu, 0u, 0u},
     0x8142u, 17u, 'G', 300u, AGX_CHIP_G17G, 0, 1, 1, 0},
    {"T6050 M5 Pro G17S",   AGXW_PROFILE_T6050_S,    0x0b031000u, 0x0001020au, {0xfffffu, 0u, 0u},
     0x6050u, 17u, 'S', 300u, AGX_CHIP_G17S, 0, 1, 1, 0},
    {"T6050 M5 Max G17C",   AGXW_PROFILE_T6050_C,    0x0b041000u, 0x0001040au, {0xffffffffu, 0xffu, 0u},
     0x6050u, 17u, 'C', 300u, AGX_CHIP_G17C, 0, 1, 1, 0},
    {"T6050 M5 Ultra G17D", AGXW_PROFILE_T6050_D,    0x0b061000u, 0x0002040au, {0xffffffffu, 0xffffffffu, 0xffffu},
     0x6050u, 17u, 'D', 300u, AGX_CHIP_G17D, 0, 1, 1, 0},

    /* M6 family (G18G HAL300 uAPI / HAL400 FW, 42-bit dual-ASC: 1 die, 2 mGPUs x 6 cores) */
    {"J804 M6 G18G",        AGXW_PROFILE_J804,       0x0c020000u, 0x00010206u, {0xfffu, 0u, 0u},
     0x8152u, 18u, 'G', 300u, AGX_CHIP_G18G, 0, 1, 1, 0},
};

static void verify_all_21_profiles_and_mesa(void)
{
    printf("[1/6] Verifying all 21 unified profiles + T6032 refusal across Glass & Mesa...\n");
    CHECK(sizeof(kAllProfiles) / sizeof(kAllProfiles[0]) == 21u, "expected 21 unified profiles");

    for (size_t i = 0; i < sizeof(kAllProfiles) / sizeof(kAllProfiles[0]); i++) {
        const struct profile_expect *e = &kAllProfiles[i];
        const struct agxw_hardware_profile *prof = agxw_profile_lookup(e->profile_id);
        CHECK(prof != NULL, e->label);
        CHECK(agxw_profile_is_unified(prof) == 1, e->label);
        CHECK(agxw_profile_is_42bit(prof) == e->expect_42bit, e->label);
        CHECK(agxw_profile_is_single_asc(prof) == e->expect_single_asc, e->label);
        CHECK(agxw_profile_needs_uat_clean(prof) ==
                  ((e->expect_single_asc || e->expect_chip_id == 0x6050u) ? 1 : 0),
              e->label);
        CHECK(agxw_profile_chip_id(prof) == e->expect_chip_id, e->label);
        CHECK(agxw_profile_gpu_generation(prof) == e->expect_gen, e->label);
        CHECK(agxw_profile_chip_variant(prof) == e->expect_variant, e->label);
        CHECK(agxw_profile_name(prof) != NULL && strlen(agxw_profile_name(prof)) > 5u, e->label);

        struct agxw_g17_params_identity id;
        memset(&id, 0, sizeof(id));
        id.id_version = e->id_version;
        id.id_counts_1 = e->id_counts_1;
        id.core_masks[0] = e->core_masks[0];
        id.core_masks[1] = e->core_masks[1];
        id.core_masks[2] = e->core_masks[2];

        struct agxw_g17_params_global gparams;
        int prc = agxw_g17_params_build(&id, prof, &gparams);
        if (prc != AGXW_G17_PARAMS_OK) {
            fprintf(stderr, "agxw_g17_params_build failed for %s: rc=%d\n", e->label, prc);
            exit(1);
        }
        CHECK(gparams.chip_id == e->expect_chip_id, e->label);
        CHECK(gparams.gpu_generation == e->expect_gen, e->label);
        CHECK(gparams.gpu_variant == e->expect_variant, e->label);
        CHECK(gparams.gpu_hal_generation == e->expect_hal, e->label);

        /* Bridge exact KMD GET_PARAMS blob into Mesa's struct drm_asahi_params_global. */
        struct drm_asahi_params_global drm;
        memset(&drm, 0, sizeof(drm));
        CHECK(sizeof(gparams) <= sizeof(drm), "KMD params fits Mesa drm_asahi_params_global");
        memcpy(&drm, &gparams, sizeof(gparams));

        enum agx_chip chip = agx_chip_from_params(&drm);
        if (chip != e->expect_mesa_chip) {
            fprintf(stderr, "Mesa chip mismatch for %s: got %d expected %d\n",
                    e->label, (int)chip, (int)e->expect_mesa_chip);
            exit(1);
        }
        int admitted = agx_params_driver_supported(&drm) ||
                       agx_params_m5_supported(&drm) ||
                       agx_params_g18g_bringup_supported(&drm);
        CHECK(admitted, e->label);

        /* Verify Mesa D3DKMT VA layout + published features + VM planner. */
        struct agxw_va_layout layout;
        CHECK(agxw_va_layout_from_params_ex(drm.gpu_generation, drm.gpu_variant,
                                            drm.vm_start, drm.vm_end,
                                            drm.vm_kernel_min_size, &layout) == 0,
              e->label);

        uint64_t pub = agx_d3dkmt_published_features(drm.features, e->expect_42bit != 0);
        if (chip == AGX_CHIP_G15G) {
            /* Verifies agx_device.c:1504 D3DKMT G15G admission requirement. */
            const uint64_t req = DRM_ASAHI_FEATURE_VM_STATUS |
                                 DRM_ASAHI_FEATURE_EXACT_PRIOR_BARRIERS;
            CHECK((pub & req) == req, "T8122 G15G D3DKMT publishes VM_STATUS | EXACT_PRIOR_BARRIERS");
        }
        if (e->expect_native_agx3_vm) {
            /* Mirror agx_open_device() (agx_device.c:1624-1716): native AGX3 places
             * the kernel heap at the top of the 42-bit address space (32 GiB). */
            struct agx_d3dkmt_vm_plan plan;
            uint64_t ksize = drm.vm_kernel_min_size > (UINT64_C(32) << 30)
                                 ? drm.vm_kernel_min_size
                                 : (UINT64_C(32) << 30);
            uint64_t kstart = drm.vm_end - ksize;
            int vrc = agx_d3dkmt_plan_native_agx3_vm(&layout, drm.vm_start, drm.vm_end,
                                                     UINT64_C(0x10000000000),
                                                     kstart, drm.vm_end, &plan);
            CHECK(vrc == AGX_D3DKMT_OK, e->label);
        }
        if (e->expect_m5_vm) {
            struct agx_d3dkmt_vm_plan plan;
            int vrc = agx_d3dkmt_plan_m5_vm(&layout, drm.vm_start, drm.vm_end,
                                            drm.vm_kernel_min_size,
                                            UINT64_C(0x10000000000),
                                            UINT64_C(0x1000000000),
                                            UINT64_C(0x1800000000), &plan);
            CHECK(vrc == AGX_D3DKMT_OK, e->label);
        }

        /* Verify adapter identity fill matches profile expectations. */
        struct agxw_adapter_identity ident;
        memset(&ident, 0, sizeof(ident));
        agxw_g17_params_identity_fill(&gparams, &ident);
        CHECK(ident.chip_id == e->expect_chip_id && ident.gpu_generation == e->expect_gen &&
                  ident.gpu_variant == e->expect_variant &&
                  ident.params_blob_size == AGXW_PARAMS_GLOBAL_G17_SIZE,
              e->label);
    }

    /* Explicit scope boundary: T6032 (M3 Ultra, G15D, 0x0706xxxx) MUST be refused everywhere. */
    struct agxw_g17_params_identity t6032_id = {
        0x07061000u, 0x0002040au, {0xffffffffu, 0xffffffffu, 0xffffu}};
    for (size_t i = 0; i < sizeof(kAllProfiles) / sizeof(kAllProfiles[0]); i++) {
        struct agxw_g17_params_global out;
        const struct agxw_hardware_profile *prof = agxw_profile_lookup(kAllProfiles[i].profile_id);
        CHECK(agxw_g17_params_build(&t6032_id, prof, &out) == AGXW_G17_PARAMS_ERR_NODEV,
              "T6032 refused by agxw_g17_params_build across all 21 profiles");
    }
    {
        struct drm_asahi_params_global bad_t6032;
        memset(&bad_t6032, 0, sizeof(bad_t6032));
        bad_t6032.chip_id = 0x6032u;
        bad_t6032.gpu_generation = 15u;
        bad_t6032.gpu_variant = 'D';
        bad_t6032.num_dies = 2u;
        bad_t6032.num_clusters_total = 8u;
        bad_t6032.num_cores_per_cluster = 10u;
        CHECK(!agx_params_driver_supported(&bad_t6032) && !agx_params_m5_supported(&bad_t6032),
              "Mesa refuses T6032 M3 Ultra");
    }

    /* Negative: mismatched silicon IDs must fail closed. */
    {
        struct agxw_g17_params_identity t6040_id = {0x0a031000u, 0x0001020au, {0xfffffu, 0u, 0u}};
        struct agxw_g17_params_global out;
        CHECK(agxw_g17_params_build(&t6040_id, agxw_profile_lookup(AGXW_PROFILE_T6041), &out) ==
                  AGXW_G17_PARAMS_ERR_NODEV,
              "T6040 silicon rejected on T6041 profile");
    }
    printf("  PASS: all 21 profiles (100%% of Linux-supported Apple Silicon GPUs) + Mesa binding + T6032 refusal\n");
}

/* ============================================================================
 * Shared Simulated Memory / UAT / Mailbox Infrastructure for Engine E2E Suites
 * ============================================================================ */

struct sim_alloc {
    uint64_t pa;
    uint8_t *cpu;
    size_t size;
    uint64_t *page_list;
};

struct sim_mbox_msg {
    uint64_t lo;
    uint64_t hi;
};

struct sim_role {
    struct sim_mbox_msg rx[SIM_MBOX_DEPTH];
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t cpu_ctrl;
    uint32_t started;
    uint32_t epmap_sent;
    uint32_t crashlog_sent;
    uint32_t iop_sent;
    uint32_t init_acked;
    uint64_t initdata_root_va;
};

enum sim_engine {
    SIM_ENG_G14 = 1,
    SIM_ENG_G15 = 2,
    SIM_ENG_AGX3 = 3,
    SIM_ENG_G16X = 4
};

struct sim_env {
    enum sim_engine engine;
    uint32_t chip_id;
    uint32_t id_version;
    uint32_t id_counts_1;
    uint32_t id_clusters;
    uint32_t core_masks[3];
    uint32_t is_g14x;
    uint32_t is_g15s_ring_header;

    uint32_t pwr_gpx;
    uint32_t pwr_gfx;
    uint32_t pwr_pmp;
    uint32_t pmgr_regs[1024];
    uint32_t boot_control;
    uint32_t gating_control;
    uint32_t boot_control_writes;

    uint32_t role_start_order[2];
    uint32_t role_start_count;
    struct sim_role roles[2];

    /* SGX KSM host-port 0x4090/0x4098 & direct 0x103a8/0x21008 backing store */
    uint64_t ksm_tag;
    uint64_t ksm_select;
    uint64_t ksm_desc[128];
    uint64_t ksm_running[2];
    uint32_t ksm_host_port_writes;
    uint32_t ksm_queues_registered;

    /* Work doorbells & recovery tracking */
    uint32_t work_doorbells;
    uint32_t devctl_doorbells;
    uint32_t recovery_doorbells;
    uint32_t inject_tvb_grow_once;

    uint64_t ticks;
    uint64_t next_pa;
    struct sim_alloc allocs[SIM_MAX_ALLOCS];
    uint32_t alloc_count;

    uint8_t *handoff;
    uint64_t handoff_pa;
    uint8_t *ttbs;
    uint64_t ttbs_pa;
    uint8_t *pagetables;
    uint64_t pagetables_pa;
    uint8_t *shared_l2;
    uint64_t shared_l2_pa;
    uint8_t *text_buf;
    uint64_t text_pa;
    uint8_t *data_gfx;
    uint64_t data_gfx_pa;
    uint8_t *data_gfx1;
    uint64_t data_gfx1_pa;
    uint8_t *shared_ro;
    uint64_t shared_ro_pa;
    uint8_t *lower_root;
    uint64_t lower_root_pa;

    struct agxw_g17_boot *boot;
    struct agxw_g17_job *job;
};

static uint8_t *sim_alloc_raw(struct sim_env *env, size_t bytes, uint64_t *pa_out,
                              uint64_t **pages_out)
{
    size_t aligned = (bytes + (size_t)SIM_PAGE - 1u) & ~((size_t)SIM_PAGE - 1u);
    uint32_t npages = (uint32_t)(aligned / (size_t)SIM_PAGE);
    CHECK(env->alloc_count < SIM_MAX_ALLOCS, "sim_alloc capacity");
    uint8_t *mem = (uint8_t *)calloc(1u, aligned);
    CHECK(mem != NULL, "calloc sim_alloc");
    uint64_t *pl = (uint64_t *)calloc(npages, sizeof(uint64_t));
    CHECK(pl != NULL, "calloc page_list");
    uint64_t pa = env->next_pa;
    env->next_pa += (uint64_t)aligned;
    for (uint32_t i = 0u; i < npages; i++)
        pl[i] = pa + (uint64_t)i * SIM_PAGE;
    struct sim_alloc *a = &env->allocs[env->alloc_count++];
    a->pa = pa;
    a->cpu = mem;
    a->size = aligned;
    a->page_list = pl;
    if (pa_out)
        *pa_out = pa;
    if (pages_out)
        *pages_out = pl;
    return mem;
}

static void sim_free_all(struct sim_env *env)
{
    for (uint32_t i = 0u; i < env->alloc_count; i++) {
        free(env->allocs[i].cpu);
        free(env->allocs[i].page_list);
    }
    env->alloc_count = 0u;
}

static uint8_t *sim_find_pa(struct sim_env *env, uint64_t pa)
{
    for (uint32_t i = 0u; i < env->alloc_count; i++) {
        struct sim_alloc *a = &env->allocs[i];
        if (pa >= a->pa && pa < a->pa + (uint64_t)a->size)
            return a->cpu + (size_t)(pa - a->pa);
    }
    return NULL;
}

static void sim_rx_push(struct sim_env *env, uint32_t role, uint64_t lo, uint8_t ep)
{
    struct sim_role *r = &env->roles[role];
    uint32_t next = (r->rx_tail + 1u) % SIM_MBOX_DEPTH;
    CHECK(next != r->rx_head, "sim mbox rx overflow");
    r->rx[r->rx_tail].lo = lo;
    r->rx[r->rx_tail].hi = (uint64_t)ep;
    r->rx_tail = next;
}

static int sim_rx_empty(const struct sim_env *env, uint32_t role)
{
    return env->roles[role].rx_head == env->roles[role].rx_tail;
}

static uint64_t sim_counter(void *ctx)
{
    struct sim_env *env = (struct sim_env *)ctx;
    env->ticks += 24u;
    return env->ticks;
}

static void sim_sleep_us(void *ctx, uint32_t us)
{
    struct sim_env *env = (struct sim_env *)ctx;
    env->ticks += (uint64_t)us * 24u;
    if (env->engine == SIM_ENG_G16X && env->boot != NULL) {
        struct agxw_g16x_boot_state *st = agxw_g16x_state(env->boot);
        if (st != NULL && st->cluster.cpu != NULL) {
            uint8_t *statb = (uint8_t *)st->cluster.cpu + AGXW_G16X_STATUS_B_OFF;
            if (ld32_le(statb, AGXW_G16X_STATB_RECOVERY_STATE) == 2u)
                st32_le(statb, AGXW_G16X_STATB_RECOVERY_STATE, 3u);
        }
    }
}

static void sim_barrier(void *ctx) { (void)ctx; }
static void sim_tlbi_all(void *ctx) { (void)ctx; }
static void sim_tlbi_asid(void *ctx, uint32_t asid) { (void)ctx; (void)asid; }
static void sim_clean_poc(void *ctx, const void *ptr, size_t len) { (void)ctx; (void)ptr; (void)len; }

static int sim_alloc_dma(void *ctx, uint32_t role, uint8_t ep, uint64_t size, uint64_t *pa)
{
    (void)role;
    (void)ep;
    struct sim_env *env = (struct sim_env *)ctx;
    (void)sim_alloc_raw(env, (size_t)(size ? size : SIM_PAGE), pa, NULL);
    return 0;
}

static int32_t sim_uat_alloc(void *ctx, uint32_t level, struct agxw_kernel_uat_page *out)
{
    (void)level;
    struct sim_env *env = (struct sim_env *)ctx;
    uint64_t pa = 0u;
    uint8_t *cpu = sim_alloc_raw(env, (size_t)SIM_PAGE, &pa, NULL);
    out->physical_address = pa;
    out->cpu_cookie = (uint64_t)(uintptr_t)cpu;
    out->platform_cookie = pa;
    return 0;
}

static void sim_uat_free(void *ctx, const struct agxw_kernel_uat_page *p) { (void)ctx; (void)p; }

static int32_t sim_uat_read64(void *ctx, const struct agxw_kernel_uat_page *p,
                              uint32_t off, uint64_t *val)
{
    (void)ctx;
    *val = ld64_le((const uint8_t *)(uintptr_t)p->cpu_cookie, off);
    return 0;
}

static int32_t sim_uat_write64(void *ctx, const struct agxw_kernel_uat_page *p,
                               uint32_t off, uint64_t val)
{
    (void)ctx;
    st64_le((uint8_t *)(uintptr_t)p->cpu_cookie, off, val);
    return 0;
}

static int32_t sim_uat_resolve(void *ctx, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    struct sim_env *env = (struct sim_env *)ctx;
    uint8_t *cpu = sim_find_pa(env, pa);
    if (cpu == NULL)
        return -1;
    out->physical_address = pa;
    out->cpu_cookie = (uint64_t)(uintptr_t)cpu;
    out->platform_cookie = pa;
    return 0;
}

static int sim_graph_alloc(void *ctx, uint32_t obj, uint32_t pages, struct agxw_g17_buffer *buf)
{
    (void)obj;
    struct sim_env *env = (struct sim_env *)ctx;
    uint64_t pa = 0u;
    uint64_t *pl = NULL;
    uint8_t *cpu = sim_alloc_raw(env, (size_t)pages * (size_t)SIM_PAGE, &pa, &pl);
    buf->cpu = cpu;
    buf->pages = pl;
    buf->cookie = pa;
    buf->page_count = pages;
    return 0;
}

static int sim_graph_release(void *ctx, struct agxw_g17_buffer *buf) { (void)ctx; (void)buf; return 0; }
static int sim_graph_sync(void *ctx, const struct agxw_g17_buffer *buf) { (void)ctx; (void)buf; return 0; }

static int sim_job_alloc(void *ctx, uint32_t purpose, uint64_t bytes, struct agxw_g17_job_memory *out)
{
    (void)purpose;
    struct sim_env *env = (struct sim_env *)ctx;
    uint64_t pa = 0u;
    uint8_t *cpu = sim_alloc_raw(env, (size_t)bytes, &pa, NULL);
    out->cpu = cpu;
    out->physical = pa;
    out->bytes = bytes;
    return 0;
}

/* ---------------- Simulated Firmware Reactions to Mailbox TX ---------------- */

static void sim_g16x_complete_work(struct sim_env *env, uint32_t dm, uint8_t prio)
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(env->boot);
    if (st == NULL)
        return;
    uint8_t *cluster = (uint8_t *)st->cluster.cpu;
    uint8_t *bundle = (uint8_t *)st->bundle.cpu;
    uint8_t *status_a = cluster + AGXW_G16X_STATUS_A_OFF;
    uint32_t work_slot = dm * 4u + (3u - (uint32_t)prio);
    uint32_t st_off = work_slot * 0x40u;
    uint32_t ring_base = AGXW_G16X_BUNDLE_WORK_RINGS + work_slot * AGXW_G16X_BUNDLE_WORK_RING_SIZE;
    uint32_t cons = ld32_le(cluster, st_off + 0x00u);
    uint32_t prod = ld32_le(cluster, st_off + 0x20u);

    while (cons != prod) {
        size_t slot_off = (size_t)ring_base + (size_t)cons * 0x18u;
        uint64_t queue_va = ld64_le(bundle, slot_off + 0x08u);
        uint16_t items_end = (uint16_t)bundle[slot_off + 0x14u] |
                             ((uint16_t)bundle[slot_off + 0x15u] << 8);
        uint8_t qid = bundle[slot_off + 0x16u];

        /* Walk real kernel UAT just like hardware: queue_va -> pointers_va -> DONE = items_end. */
        uint64_t qrec_pa = 0u, ptr_pa = 0u, pte = 0u;
        if (agxw_kernel_uat_translate(&env->boot->mapper, queue_va, &qrec_pa, &pte) == 0) {
            uint8_t *qrec_cpu = sim_find_pa(env, qrec_pa);
            if (qrec_cpu != NULL) {
                uint64_t ptr_va = ld64_le(qrec_cpu, 0x00u);
                if (agxw_kernel_uat_translate(&env->boot->mapper, ptr_va, &ptr_pa, &pte) == 0) {
                    uint8_t *ptr_cpu = sim_find_pa(env, ptr_pa);
                    if (ptr_cpu != NULL)
                        st32_le(ptr_cpu, 0x00u, (uint32_t)items_end);
                }
            }
        }
        /* Advance hardware stamp for this QID by +0x100 (matching generation << 8). */
        if (qid < 128u && st->stamps[0].cpu != NULL) {
            uint32_t cur = ld32_le((uint8_t *)st->stamps[0].cpu, (size_t)qid * 4u);
            st32_le((uint8_t *)st->stamps[0].cpu, (size_t)qid * 4u, cur + 0x100u);
            if (st->stamps[1].cpu != NULL)
                st32_le((uint8_t *)st->stamps[1].cpu, (size_t)qid * 4u, cur + 0x100u);
        }

        /* Enqueue EVENT_TAG_STAMP (and injected EVENT_TAG_TVB_GROW) at StatusA + 0x2c0. */
        uint8_t *status_a_ev = status_a + 0x2c0u;
        uint32_t ev_prod = ld32_le(status_a, 0x040u + 0x20u);
        size_t ev_off = (size_t)ev_prod * 0x48u;
        memset(status_a_ev + ev_off, 0, 0x48u);
        st32_le(status_a_ev, ev_off + 0x00u, 1u); /* EVENT_TAG_STAMP */
        st64_le(status_a_ev, ev_off + 0x04u, UINT64_C(1) << (qid & 63u));
        ev_prod = (ev_prod + 1u) % 256u;
        st32_le(status_a, 0x040u + 0x20u, ev_prod);

        if (dm == AGXW_G16X_DM_FRAGMENT && env->inject_tvb_grow_once) {
            env->inject_tvb_grow_once = 0u;
            size_t grow_off = (size_t)ev_prod * 0x48u;
            memset(status_a_ev + grow_off, 0, 0x48u);
            st32_le(status_a_ev, grow_off + 0x00u, 6u); /* EVENT_TAG_TVB_GROW */
            st32_le(status_a_ev, grow_off + 0x04u, 5u); /* vm_slot */
            st32_le(status_a_ev, grow_off + 0x08u, 0u); /* buffer_slot */
            st32_le(status_a_ev, grow_off + 0x0cu, 1u); /* counter */
            st32_le(status_a_ev, grow_off + 0x10u, 0u); /* subpipe */
            st64_le(status_a_ev, grow_off + 0x14u, 1u); /* halt_count */
            ev_prod = (ev_prod + 1u) % 256u;
            st32_le(status_a, 0x040u + 0x20u, ev_prod);
        }

        cons = (cons + 1u) % 256u;
    }

    st32_le(cluster, st_off + 0x00u, prod);
    st32_le(cluster, st_off + 0x10u, prod);
}

static void sim_handle_tx(struct sim_env *env, uint32_t role, uint8_t ep, uint64_t msg)
{
    struct sim_role *r = &env->roles[role];
    if (ep == 0x00u) {
        uint32_t mtype = (uint32_t)((msg >> 52) & 0xffu);
        if (mtype == 2u) { /* HELLO_REPLY -> send EPMAP */
            uint32_t bm0 = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 4) | (1u << 8);
            uint32_t bm1 = (1u << 0) | (1u << 1); /* EP 0x20, 0x21 */
            sim_rx_push(env, role, ((uint64_t)8u << 52) | ((uint64_t)0u << 32) | bm0, 0x00u);
            sim_rx_push(env, role,
                        ((uint64_t)8u << 52) | (UINT64_C(1) << 51) | ((uint64_t)1u << 32) | bm1,
                        0x00u);
        } else if (mtype == 8u) { /* EPMAP_REPLY */
            uint32_t last = (uint32_t)((msg >> 51) & 1u);
            if (last && !r->iop_sent) {
                r->iop_sent = 1u;
                if (env->engine == SIM_ENG_G15) {
                    /* G15 sends crashlog buffer request on EP 1 before AP_PWR */
                    sim_rx_push(env, role,
                                ((uint64_t)1u << 52) | ((uint64_t)4u << 44) | UINT64_C(0x10000),
                                0x01u);
                } else if (env->engine == SIM_ENG_G14 || env->engine == SIM_ENG_AGX3) {
                    /* G14 & AGX3 wait for spontaneous IOP_PWR_ACK (type 7, state 0x20) */
                    sim_rx_push(env, role, ((uint64_t)7u << 52) | 0x20u, 0x00u);
                }
            }
        } else if (mtype == 6u) { /* SET_IOP_PWR -> IOP_PWR_ACK (type 7) */
            sim_rx_push(env, role, ((uint64_t)7u << 52) | (msg & 0xffffu), 0x00u);
        } else if (mtype == 7u || mtype == 11u) { /* SET_AP_PWR -> AP_PWR_ACK (type 11) */
            sim_rx_push(env, role, ((uint64_t)11u << 52) | (msg & 0xffffu), 0x00u);
        } else if (mtype == 5u) { /* STARTEP */
            uint32_t sep = (uint32_t)((msg >> 32) & 0xffu);
            if (sep == 1u && env->engine == SIM_ENG_AGX3 && !r->crashlog_sent) {
                r->crashlog_sent = 1u;
                uint64_t data_pa = (role == 0u) ? env->data_gfx_pa : env->data_gfx1_pa;
                uint64_t view_va = (data_pa + 0xa0000u) & ((UINT64_C(1) << 40) - 1u);
                sim_rx_push(env, role, ((uint64_t)1u << 52) | ((uint64_t)0x10u << 44) | view_va,
                            0x01u);
            }
        }
        return;
    }

    if (ep == 0x20u) { /* EP_FIRMWARE: InitData */
        r->init_acked = 1u;
        if (env->engine == SIM_ENG_G14) {
            struct agxw_g14v27_boot_state *s =
                (env->boot && env->boot->g14)
                    ? (struct agxw_g14v27_boot_state *)env->boot->g14
                    : NULL;
            if (s != NULL) {
                if (s->status.buf.cpu != NULL)
                    st32_le((uint8_t *)s->status.buf.cpu, 0x14u, 1u);
                if (s->control.buf.cpu != NULL) {
                    uint32_t inst_off = env->is_g14x ? G14V27_CTL_INSTALL_REQ_G14X
                                                     : G14V27_CTL_INSTALL_REQ;
                    st32_le((uint8_t *)s->control.buf.cpu, inst_off, 0u);
                }
            }
        } else if (env->engine == SIM_ENG_G15) {
            struct agxw_g15_boot_state *s = (struct agxw_g15_boot_state *)env->boot->g15;
            if (s != NULL) {
                uint8_t *ctrl = (uint8_t *)s->init[AGXW_G15_ID_CONTROL].buf.cpu;
                if (ctrl)
                    st32_le(ctrl, 0x14u, 1u); /* CTRL_READY = 0x14 */
                /* Also retire initial boot NOP in DevCtl state if staged. */
                uint8_t *st_cpu = (uint8_t *)s->init[AGXW_G15_ID_DEVCTRL_STATE].buf.cpu;
                if (st_cpu) {
                    uint32_t w = ld32_le(st_cpu, 0x20u); /* STATE_WRITE */
                    st32_le(st_cpu, 0x00u, w);           /* STATE_READ */
                    st32_le(st_cpu, env->is_g15s_ring_header ? 8u : 0x10u, w);
                }
            }
        } else if (env->engine == SIM_ENG_AGX3) {
            /* Dual-ASC AGX3 sends InitData ACK (0x0009 << 48) on EP 0x20 */
            sim_rx_push(env, role, UINT64_C(0x0009000000000000), 0x20u);
            /* Also mark StatusA ready + advance report openings cleanly */
            if (env->boot && env->boot->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu) {
                uint8_t *priv = (uint8_t *)env->boot->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu;
                (void)priv;
            }
        } else if (env->engine == SIM_ENG_G16X) {
            struct agxw_g16x_boot_state *st = agxw_g16x_state(env->boot);
            if (st != NULL) {
                uint8_t *cluster = (uint8_t *)st->cluster.cpu;
                st32_le(cluster, AGXW_G16X_STATUS_A_OFF + 0x14u, 1u);
            }
        }
        return;
    }

    if (ep == 0x21u) { /* EP_DOORBELL */
        uint32_t op = (uint32_t)((msg >> 48) & 0xffffu);
        if (env->engine == SIM_ENG_G14) {
            struct agxw_g14v27_boot_state *s =
                (env->boot && env->boot->g14)
                    ? (struct agxw_g14v27_boot_state *)env->boot->g14
                    : NULL;
            env->devctl_doorbells++;
            if (s != NULL) {
                /* 1. Retire DevCtl channel & mirror host idle_gen into CTL_IDLE_ACK. */
                uint8_t *dstate = (uint8_t *)s->channels[2u * G14V27_DEVCTL_RING].buf.cpu;
                if (dstate != NULL) {
                    uint32_t wr = ld32_le(dstate, 0x20u);
                    if (ld32_le(dstate, 0x00u) != wr || ld32_le(dstate, 0x10u) != wr) {
                        st32_le(dstate, 0x00u, wr);
                        st32_le(dstate, 0x10u, wr);
                    }
                }
                if (s->globals.buf.cpu != NULL && s->control.buf.cpu != NULL) {
                    uint32_t glb_off = env->is_g14x ? G14V27_GLB_IDLE_GEN_G14X
                                                    : G14V27_GLB_IDLE_GEN;
                    uint32_t ack_off = env->is_g14x ? G14V27_CTL_IDLE_ACK_G14X
                                                    : G14V27_CTL_IDLE_ACK;
                    uint32_t host_gen = ld32_le((uint8_t *)s->globals.buf.cpu, glb_off);
                    st32_le((uint8_t *)s->control.buf.cpu, ack_off, host_gen);
                }
                /* 2. Retire any newly queued DM work (TA=0, FS=1, CP=2) and advance stamps. */
                for (uint32_t dm = 0u; dm < 3u; dm++) {
                    struct agxw_g14v27_dm_queue *q = &s->queues[dm];
                    uint8_t *pos = (uint8_t *)q->positions.buf.cpu;
                    uint8_t *sstate = (uint8_t *)s->channels[2u * q->submit_ring].buf.cpu;
                    if (pos == NULL)
                        continue;
                    uint32_t head = ld32_le(pos, 0x40u);
                    uint32_t retired = ld32_le(pos, 0x00u);
                    if (head != retired) {
                        st32_le(pos, 0x00u, head);
                        if (sstate != NULL) {
                            uint32_t swr = ld32_le(sstate, 0x20u);
                            st32_le(sstate, 0x00u, swr);
                            st32_le(sstate, 0x10u, swr);
                        }
                        uint32_t target = q->stamp_cur != 0u ? q->stamp_cur : 0x100u;
                        size_t soff = (size_t)(q->event_slot & 127u) * G14V27_EVENT_STAMP_STRIDE;
                        if (s->stamps.buf.cpu != NULL)
                            st32_le((uint8_t *)s->stamps.buf.cpu, soff, target);
                        if (s->fw_stamps.buf.cpu != NULL)
                            st32_le((uint8_t *)s->fw_stamps.buf.cpu, soff, target);
                    }
                }
            }
        } else if (env->engine == SIM_ENG_G15) {
            struct agxw_g15_boot_state *s = (struct agxw_g15_boot_state *)env->boot->g15;
            if (s != NULL) {
                uint8_t *st_cpu = (uint8_t *)s->init[AGXW_G15_ID_DEVCTRL_STATE].buf.cpu;
                if (st_cpu) {
                    uint32_t w = ld32_le(st_cpu, 0x20u); /* STATE_WRITE */
                    st32_le(st_cpu, 0x00u, w);           /* STATE_READ */
                    st32_le(st_cpu, env->is_g15s_ring_header ? 8u : 0x10u, w);
                    uint8_t *fwdata = (uint8_t *)s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu;
                    uint8_t *gen_cpu = (uint8_t *)s->devctl_gen.buf.cpu;
                    if (fwdata && gen_cpu)
                        st32_le(fwdata, 0xedc8u, ld32_le(gen_cpu, 0u));
                }
            }
            env->devctl_doorbells++;
        } else if (env->engine == SIM_ENG_AGX3) {
            env->devctl_doorbells++;
            /* Complete GFX/GFX1 control/openings & idle policy ring consumers in PrivateCluster */
            if (env->boot && env->boot->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu) {
                uint8_t *priv = (uint8_t *)env->boot->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].cpu;
                size_t sz = (size_t)env->boot->graph.buffers[AGXW_G17_PRIVATE_CLUSTER].page_count *
                            (size_t)SIM_PAGE;
                /* Advance any 0x40-aligned ring state where prod(+0x20) != cons(+0x00) */
                for (size_t off = 0u; off + 0x24u <= sz; off += 0x40u) {
                    uint32_t c0 = ld32_le(priv, off + 0x00u);
                    uint32_t prod = ld32_le(priv, off + 0x20u);
                    if (prod > 0u && prod < 64u && c0 != prod) {
                        st32_le(priv, off + 0x00u, prod);
                        st32_le(priv, off + 0x10u, prod);
                    }
                }
            }
        } else if (env->engine == SIM_ENG_G16X) {
            if (op == 0x83u) {
                env->work_doorbells++;
                uint32_t dm = (uint32_t)(msg & 0x3u);
                uint8_t prio = (uint8_t)((msg >> 2) & 0x3u);
                sim_g16x_complete_work(env, dm, prio);
            } else if (op == 0x84u) {
                env->devctl_doorbells++;
                struct agxw_g16x_boot_state *st = agxw_g16x_state(env->boot);
                if (st) {
                    uint8_t *cl = (uint8_t *)st->cluster.cpu;
                    uint32_t prod = ld32_le(cl, 0x300u + 0x20u);
                    st32_le(cl, 0x300u + 0x00u, prod);
                }
            } else if (op == 0x86u) {
                env->recovery_doorbells++;
                struct agxw_g16x_boot_state *st = agxw_g16x_state(env->boot);
                if (st) {
                    uint8_t *statb = (uint8_t *)st->cluster.cpu + AGXW_G16X_STATUS_B_OFF;
                    st32_le(statb, AGXW_G16X_STATB_RECOVERY_STATE, 1u);
                }
            }
        }
    }
}

static uint32_t sim_read32(void *ctx, uint32_t win, uint32_t off)
{
    struct sim_env *env = (struct sim_env *)ctx;
    if (win == AGXW_G17_WINDOW_SGX) {
        if (off >= 0xe80000u && off < 0xe81000u && (off & 3u) == 0u)
            return env->pmgr_regs[(off - 0xe80000u) >> 2];
        if (off == 0xe90000u)
            return env->boot_control;
        if (off == 0x000018u || off == 0xd04020u)
            return env->gating_control;
        if (off == 0xd04000u)
            return env->id_version;
        if (off == 0xd04010u)
            return env->id_counts_1;
        if (off == 0xd0401cu)
            return env->id_clusters;
        if (off == 0xd01000u || off == 0xe01000u)
            return 0xfu;
        if (off == 0xd01500u || off == 0xe01500u)
            return env->core_masks[0];
        if (off == 0xd01514u || off == 0xe01504u)
            return env->core_masks[1];
        if (off == 0xe01508u)
            return env->core_masks[2];
        return 0u;
    }

    if (env->engine == SIM_ENG_G14 && win == AGXW_G17_WINDOW_GFX1) {
        if (off == G14V27_PMGR_PS_PMP_OFF)
            return env->pwr_pmp;
        if (off == G14V27_PMGR_PS_GFX_OFF)
            return env->pwr_gfx;
        return 0u;
    }

    uint32_t role = (win == AGXW_G17_WINDOW_GFX1) ? 1u : 0u;
    if (off == 0x44u)
        return env->roles[role].cpu_ctrl;
    if (off == 0x48u)
        return (env->roles[role].cpu_ctrl & (1u << 4)) ? 0x01u : 0x22u;
    if (off == 0x8110u || off == 0x110u)
        return 0u; /* A2I never full */
    if (off == 0x8114u || off == 0x114u)
        return sim_rx_empty(env, role) ? (1u << 17) : 0u;
    return 0u;
}

static void sim_write32(void *ctx, uint32_t win, uint32_t off, uint32_t val)
{
    struct sim_env *env = (struct sim_env *)ctx;
    if (win == AGXW_G17_WINDOW_SGX) {
        if (off >= 0xe80000u && off < 0xe81000u && (off & 3u) == 0u)
            env->pmgr_regs[(off - 0xe80000u) >> 2] = (val & 0xfu) | ((val & 0xfu) << 4);
        else if (off == 0xe90000u) {
            env->boot_control = val;
            env->boot_control_writes++;
        } else if (off == 0x000018u || off == 0xd04020u)
            env->gating_control = val;
        return;
    }
    if (env->engine == SIM_ENG_G14 && win == AGXW_G17_WINDOW_GFX1) {
        if (off == G14V27_PMGR_PS_PMP_OFF)
            env->pwr_pmp = (val & 0xfu) | ((val & 0xfu) << 4);
        else if (off == G14V27_PMGR_PS_GFX_OFF)
            env->pwr_gfx = (val & 0xfu) | ((val & 0xfu) << 4);
        return;
    }
    uint32_t role = (win == AGXW_G17_WINDOW_GFX1) ? 1u : 0u;
    if (off == 0x44u) {
        uint32_t prev = env->roles[role].cpu_ctrl;
        env->roles[role].cpu_ctrl = val;
        if ((val & (1u << 4)) && !(prev & (1u << 4))) {
            if (env->role_start_count < 2u)
                env->role_start_order[env->role_start_count++] = role;
            env->roles[role].started = 1u;
            /* Firmware links PAGETABLES L1[2] -> SHARED_L2 | 0x403 and writes PPL handoff */
            st64_le(env->pagetables, 2u * 8u, env->shared_l2_pa | 0x403u);
            if (env->engine == SIM_ENG_G14) {
                st64_le(env->handoff, G14V27_HANDOFF_MAGIC_FW_OFF, G14V27_HANDOFF_MAGIC_VALUE);
            } else if (env->engine == SIM_ENG_G15) {
                st64_le(env->handoff, 0x08u, UINT64_C(0x4b1d000000000003));
            }
            /* Enqueue RTKit v12 HELLO */
            sim_rx_push(env, role, ((uint64_t)1u << 52) | (12u << 16) | 12u, 0x00u);
        }
    }
}

static uint64_t sim_read64(void *ctx, uint32_t win, uint32_t off)
{
    struct sim_env *env = (struct sim_env *)ctx;
    if (win == AGXW_G17_WINDOW_SGX) {
        if (off == 0x4098u) {
            uint32_t qid = (uint32_t)((env->ksm_tag >> 43) & 0x7fu);
            uint32_t reg = (uint32_t)(env->ksm_tag & 0xfffffu);
            if (reg == 0x21008u && qid < 128u)
                return env->ksm_desc[qid];
            return 0u;
        }
        if (off == 0x21008u && env->ksm_select < 128u)
            return env->ksm_desc[env->ksm_select];
        if (off == 0x21038u)
            return env->ksm_running[0];
        if (off == 0x21040u)
            return env->ksm_running[1];
        return 0u;
    }
    uint32_t role = (win == AGXW_G17_WINDOW_GFX1) ? 1u : 0u;
    struct sim_role *r = &env->roles[role];
    if (off == 0x8830u || off == 0x830u)
        return sim_rx_empty(env, role) ? 0u : r->rx[r->rx_head].lo;
    if (off == 0x8838u || off == 0x838u) {
        if (sim_rx_empty(env, role))
            return 0u;
        uint64_t hi = r->rx[r->rx_head].hi;
        r->rx_head = (r->rx_head + 1u) % SIM_MBOX_DEPTH;
        return hi;
    }
    return 0u;
}

static uint64_t sim_tx_lo[2];

static void sim_write64(void *ctx, uint32_t win, uint32_t off, uint64_t val)
{
    struct sim_env *env = (struct sim_env *)ctx;
    if (win == AGXW_G17_WINDOW_SGX) {
        if (off == 0x4090u) {
            env->ksm_tag = val;
        } else if (off == 0x4098u) {
            uint32_t qid = (uint32_t)((env->ksm_tag >> 43) & 0x7fu);
            uint32_t reg = (uint32_t)(env->ksm_tag & 0xfffffu);
            if (reg == 0x21008u && qid < 128u) {
                env->ksm_desc[qid] = val;
                env->ksm_host_port_writes++;
            }
        } else if (off == 0x103a8u) {
            env->ksm_select = val;
        } else if (off == 0x21008u && env->ksm_select < 128u) {
            env->ksm_desc[env->ksm_select] = val;
        } else if (off == 0x21068u) {
            env->ksm_running[0] |= val;
            env->ksm_queues_registered++;
        } else if (off == 0x21070u) {
            env->ksm_running[1] |= val;
        } else if (off == 0x21078u) {
            env->ksm_running[0] &= ~val;
        } else if (off == 0x21080u) {
            env->ksm_running[1] &= ~val;
        }
        return;
    }
    uint32_t role = (win == AGXW_G17_WINDOW_GFX1) ? 1u : 0u;
    if (off == 0x8800u || off == 0x800u) {
        sim_tx_lo[role] = val;
    } else if (off == 0x8808u || off == 0x808u) {
        sim_handle_tx(env, role, (uint8_t)(val & 0xffu), sim_tx_lo[role]);
    }
}

static void sim_init_env(struct sim_env *env, enum sim_engine engine, uint32_t chip_id,
                         uint32_t id_ver, uint32_t id_c1, uint32_t id_cl,
                         uint32_t m0, uint32_t m1, uint32_t m2, uint64_t dram_base,
                         struct agxw_g17_boot_ops *ops, struct agxw_g17_boot_config *cfg)
{
    memset(env, 0, sizeof(*env));
    env->engine = engine;
    env->chip_id = chip_id;
    env->id_version = id_ver;
    env->id_counts_1 = id_c1;
    env->id_clusters = id_cl;
    env->core_masks[0] = m0;
    env->core_masks[1] = m1;
    env->core_masks[2] = m2;
    env->pwr_pmp = 0xffu;
    env->pwr_gfx = 0xffu;
    env->pwr_gpx = 0xffu;
    env->boot_control = 0x30000u;
    for (uint32_t i = 0u; i < 1024u; i++)
        env->pmgr_regs[i] = 0xffu;
    env->next_pa = dram_base;

    size_t data_gfx_sz = (engine == SIM_ENG_AGX3) ? (size_t)AGXW_G17_DATA_SIZE_GFX_26B123 : 0x200000u;
    size_t data_gfx1_sz = (engine == SIM_ENG_AGX3) ? (size_t)AGXW_G17_DATA_SIZE_GFX1_26B123 : 0x200000u;
    env->handoff = sim_alloc_raw(env, (size_t)AGXW_G17_HANDOFF_MIN, &env->handoff_pa, NULL);
    env->ttbs = sim_alloc_raw(env, (size_t)AGXW_G17_TTBS_MIN, &env->ttbs_pa, NULL);
    env->pagetables = sim_alloc_raw(env, (size_t)AGXW_G17_PAGETABLES_MIN, &env->pagetables_pa, NULL);
    env->shared_l2 = sim_alloc_raw(env, (size_t)SIM_PAGE, &env->shared_l2_pa, NULL);
    env->text_buf = sim_alloc_raw(env, 0x80000u, &env->text_pa, NULL);
    env->data_gfx = sim_alloc_raw(env, data_gfx_sz, &env->data_gfx_pa, NULL);
    env->data_gfx1 = sim_alloc_raw(env, data_gfx1_sz, &env->data_gfx1_pa, NULL);
    env->shared_ro = sim_alloc_raw(env, 0x10000u, &env->shared_ro_pa, NULL);
    env->lower_root = sim_alloc_raw(env, (size_t)SIM_PAGE, &env->lower_root_pa, NULL);

    memset(ops, 0, sizeof(*ops));
    ops->context = env;
    ops->read32 = sim_read32;
    ops->write32 = sim_write32;
    ops->read64 = sim_read64;
    ops->write64 = sim_write64;
    ops->sleep_us = sim_sleep_us;
    ops->stall_us = sim_sleep_us;
    ops->counter = sim_counter;
    ops->barrier = sim_barrier;
    ops->tlbi_all = sim_tlbi_all;
    ops->alloc_dma = sim_alloc_dma;
    ops->tlbi_asid = sim_tlbi_asid;
    ops->clean_poc = sim_clean_poc;

    memset(cfg, 0, sizeof(*cfg));
    cfg->regions[AGXW_G17_REGION_HANDOFF] = (struct agxw_g17_memory_region){
        env->handoff_pa, AGXW_G17_HANDOFF_MIN, env->handoff};
    cfg->regions[AGXW_G17_REGION_TTBS] = (struct agxw_g17_memory_region){
        env->ttbs_pa, AGXW_G17_TTBS_MIN, env->ttbs};
    cfg->regions[AGXW_G17_REGION_PAGETABLES] = (struct agxw_g17_memory_region){
        env->pagetables_pa, AGXW_G17_PAGETABLES_MIN, env->pagetables};
    cfg->regions[AGXW_G17_REGION_SHARED_L2] = (struct agxw_g17_memory_region){
        env->shared_l2_pa, SIM_PAGE, env->shared_l2};
    cfg->regions[AGXW_G17_REGION_DATA_GFX] = (struct agxw_g17_memory_region){
        env->data_gfx_pa, data_gfx_sz, env->data_gfx};
    cfg->regions[AGXW_G17_REGION_DATA_GFX1] = (struct agxw_g17_memory_region){
        env->data_gfx1_pa, data_gfx1_sz, env->data_gfx1};
    cfg->g15c_text = (struct agxw_g17_memory_region){env->text_pa, 0x80000u, env->text_buf};
    cfg->g15c_shared_ro = (struct agxw_g17_memory_region){env->shared_ro_pa, 0x10000u, env->shared_ro};
    cfg->lower_root = (struct agxw_kernel_uat_page){
        env->lower_root_pa, (uint64_t)(uintptr_t)env->lower_root, env->lower_root_pa};
    cfg->uat_ops = (struct agxw_kernel_uat_ops){
        env, sim_uat_alloc, sim_uat_free, sim_uat_read64, sim_uat_write64, sim_tlbi_all,
        sim_uat_resolve};
    cfg->graph_ops = (struct agxw_g17_ops){env, sim_graph_alloc, sim_graph_release, sim_graph_sync};
    cfg->counter_hz = UINT64_C(24000000);
    cfg->qpc_hz = UINT64_C(24000000);
    for (uint32_t i = 0u; i < 5u; i++) {
        cfg->counter_windows[i].counter_ticks = 24000u;
        cfg->counter_windows[i].qpc_ticks = 24000u;
    }
    cfg->chip_id = chip_id;
}

/* ============================================================================
 * Suite 2: Wave 1 & 3A — agxw_g14_v27_2 (LAYOUT_G14G & LAYOUT_G14X)
 * ============================================================================ */

static void run_one_g14(const char *label, uint32_t profile_id, uint32_t chip_id,
                        uint32_t id_ver, uint32_t id_c1, uint32_t id_cl,
                        uint32_t m0, uint32_t m1, uint32_t m2, int is_g14x, uint64_t dram_base)
{
    struct sim_env *env = (struct sim_env *)calloc(1u, sizeof(*env));
    struct agxw_g17_boot *boot = (struct agxw_g17_boot *)calloc(1u, sizeof(*boot));
    struct agxw_g17_boot_ops ops;
    struct agxw_g17_boot_config cfg;
    CHECK(env && boot, label);

    sim_init_env(env, SIM_ENG_G14, chip_id, id_ver, id_c1, id_cl, m0, m1, m2, dram_base, &ops, &cfg);
    env->is_g14x = (uint32_t)is_g14x;
    env->boot = boot;
    cfg.is_g14_v27_2 = 1u;

    int rc = agxw_g17_boot_run(boot, &ops, &cfg);
    if (rc != AGXW_G17_BOOT_OK) {
        fprintf(stderr, "FAIL g14 boot %s: rc=%d stage=%u detail=0x%llx\n",
                label, rc, boot->trace.stage, (unsigned long long)boot->trace.detail);
        exit(1);
    }
    CHECK(boot->running == 1u && boot->g14 != NULL, label);

    /* Verify live boot trace feeds agxw_g17_params_build cleanly. */
    struct agxw_g17_params_identity pid = {
        boot->trace.id_version, boot->trace.id_counts_1,
        {boot->trace.core_masks[0], boot->trace.core_masks[1], boot->trace.core_masks[2]}};
    struct agxw_g17_params_global gparams;
    CHECK(agxw_g17_params_build(&pid, agxw_profile_lookup(profile_id), &gparams) == 0, label);
    CHECK(gparams.chip_id == chip_id, label);

    struct agxw_g17_gpu_off_result off_r;
    CHECK(agxw_g17_boot_gpu_off(boot, &off_r) == 0, label);
    CHECK(boot->powered_off == 1u, label);

    sim_free_all(env);
    free(boot);
    free(env);
}

static void verify_g14_v27_2_lifecycle(void)
{
    printf("[2/6] Running simulated-HW E2E lifecycle for Wave 1 & 3A (agxw_g14_v27_2)...\n");
    run_one_g14("T8112 M2 G14G",       AGXW_PROFILE_T8112,     0x8112u, 0x05021000u, 0x0001010au, 1u << 12,
                0x3ffu, 0u, 0u, 0, UINT64_C(0x800000000));
    run_one_g14("T6000 M1 Pro G13S",   AGXW_PROFILE_T6000_V27, 0x6000u, 0x04031000u, 0x00010208u, 2u << 12,
                0xffffu, 0u, 0u, 0, UINT64_C(0x10000000000));
    run_one_g14("T6001 M1 Max G13C",   AGXW_PROFILE_T6001,     0x6001u, 0x04041000u, 0x00010408u, 4u << 12,
                0xffffffffu, 0u, 0u, 0, UINT64_C(0x10000000000));
    run_one_g14("T6002 M1 Ultra G13D", AGXW_PROFILE_T6002,     0x6002u, 0x04041000u, 0x00020408u, 8u << 12,
                0xffffffffu, 0xffffffffu, 0u, 0, UINT64_C(0x10000000000));
    run_one_g14("T6020 M2 Pro G14S",   AGXW_PROFILE_T6020,     0x6020u, 0x06031000u, 0x0001020au, 0u,
                0xfffffu, 0u, 0u, 1, UINT64_C(0x10000000000));
    run_one_g14("T6021 M2 Max G14C",   AGXW_PROFILE_T6021,     0x6021u, 0x06041000u, 0x0001040au, 0u,
                0xffffffffu, 0xffu, 0u, 1, UINT64_C(0x10000000000));
    run_one_g14("T6022 M2 Ultra G14D", AGXW_PROFILE_T6022,     0x6022u, 0x06041000u, 0x0002040au, 0u,
                0xffffffffu, 0xffffffffu, 0xffffu, 1, UINT64_C(0x10000000000));
    printf("  PASS: all 7 G13/G14 v27.2 SoCs (LAYOUT_G14G + LAYOUT_G14X + dual-die Ultra) booted, built params, and powered off\n");
}

/* ============================================================================
 * Suite 3: Wave 2 — agxw_g15 (T8122 M3, T6030 M3 Pro RingHeader, T8132 M4)
 * ============================================================================ */

static void run_one_g15(const char *label, uint32_t profile_id, uint32_t chip_id,
                        uint32_t id_ver, uint32_t id_c1, uint32_t m0, uint32_t m1,
                        int ring_header, int expect_fail)
{
    struct sim_env *env = (struct sim_env *)calloc(1u, sizeof(*env));
    struct agxw_g17_boot *boot = (struct agxw_g17_boot *)calloc(1u, sizeof(*boot));
    struct agxw_g17_boot_ops ops;
    struct agxw_g17_boot_config cfg;
    CHECK(env && boot, label);

    sim_init_env(env, SIM_ENG_G15, chip_id, id_ver, id_c1, 0u, m0, m1, 0u,
                 UINT64_C(0x10000000000), &ops, &cfg);
    env->is_g15s_ring_header = (uint32_t)ring_header;
    env->boot = boot;
    cfg.is_g15c = 1u;

    int rc = agxw_g17_boot_run(boot, &ops, &cfg);
    if (expect_fail) {
        CHECK(rc == AGXW_G17_BOOT_ERR_IDENTITY, label);
    } else {
        if (rc != AGXW_G17_BOOT_OK) {
            fprintf(stderr, "FAIL g15 boot %s: rc=%d stage=%u detail=0x%llx\n",
                    label, rc, boot->trace.stage, (unsigned long long)boot->trace.detail);
            exit(1);
        }
        CHECK(boot->running == 1u && boot->g15 != NULL, label);

        struct agxw_g17_params_identity pid = {
            boot->trace.id_version, boot->trace.id_counts_1,
            {boot->trace.core_masks[0], boot->trace.core_masks[1], boot->trace.core_masks[2]}};
        struct agxw_g17_params_global gparams;
        CHECK(agxw_g17_params_build(&pid, agxw_profile_lookup(profile_id), &gparams) == 0, label);
        CHECK(gparams.chip_id == chip_id, label);

        struct agxw_g17_gpu_off_result off_r;
        CHECK(agxw_g17_boot_gpu_off(boot, &off_r) == 0, label);
        CHECK(boot->powered_off == 1u, label);
    }

    sim_free_all(env);
    free(boot);
    free(env);
}

static void verify_g15_lifecycle(void)
{
    printf("[3/6] Running simulated-HW E2E lifecycle for Wave 2 (agxw_g15 26B123 + T6032 refusal)...\n");
    run_one_g15("T8122 M3 G15G",       AGXW_PROFILE_T8122, 0x8122u, 0x07022000u, 0x00010100u, 0x3ffu, 0u, 0, 0);
    run_one_g15("T6030 M3 Pro G15S",   AGXW_PROFILE_J514S, 0x6030u, 0x07031100u, 0x00110209u, 0xfffffu, 0u, 0, 0);
    run_one_g15("T8132 M4 G16G",       AGXW_PROFILE_T8132, 0x8132u, 0x0a021100u, 0x0011010au, 0x3ffu, 0u, 0, 0);
    run_one_g15("T6032 M3 Ultra REFUSE", AGXW_PROFILE_J516C, 0x6031u, 0x07061000u, 0x0002040au, 0xffffffffu, 0xffffffffu, 0, 1);
    printf("  PASS: T8122 (G15G), T6030 (G15S StateBlock), T8132 (G16G HAL200) booted & off + T6032 refused\n");
}

/* ============================================================================
 * Suite 4: Wave 3B & 4A — agxw_agx3 Dual-ASC (T8140, J704, T6050 S/C/D)
 * ============================================================================ */

static void run_one_agx3(const char *label, uint32_t profile_id, uint32_t chip_id,
                         uint32_t chip_variant, uint32_t g17p_regs, uint32_t board_j704,
                         uint32_t m5_graph, uint32_t id_ver, uint32_t id_c1,
                         uint32_t m0, uint32_t m1, uint32_t m2, uint32_t expect_first_role,
                         int expect_boot_ctl_writes)
{
    struct sim_env *env = (struct sim_env *)calloc(1u, sizeof(*env));
    struct agxw_g17_boot *boot = (struct agxw_g17_boot *)calloc(1u, sizeof(*boot));
    struct agxw_g17_boot_ops ops;
    struct agxw_g17_boot_config cfg;
    CHECK(env && boot, label);

    sim_init_env(env, SIM_ENG_AGX3, chip_id, id_ver, id_c1, 0u, m0, m1, m2,
                 UINT64_C(0x10000000000), &ops, &cfg);
    env->boot = boot;
    cfg.chip_variant = chip_variant;
    cfg.g17p_regs = g17p_regs;
    cfg.board_j704 = board_j704;
    cfg.m5_graph = m5_graph;
    cfg.idle_off_us = 100000u;

    int rc = agxw_g17_boot_run(boot, &ops, &cfg);
    if (rc != AGXW_G17_BOOT_OK) {
        fprintf(stderr, "FAIL agx3 boot %s: rc=%d stage=%u detail=0x%llx\n",
                label, rc, boot->trace.stage, (unsigned long long)boot->trace.detail);
        exit(1);
    }
    CHECK(boot->running == 1u, label);
    CHECK(env->role_start_count == 2u && env->role_start_order[0] == expect_first_role, label);
    if (expect_boot_ctl_writes == 0)
        CHECK(env->boot_control_writes == 0u, "T8140 must not write BOOT_CONTROL");
    else
        CHECK(env->boot_control_writes > 0u, "T8142/T6050 must write BOOT_CONTROL");

    struct agxw_g17_params_identity pid = {
        boot->trace.id_version, boot->trace.id_counts_1,
        {boot->trace.core_masks[0], boot->trace.core_masks[1], boot->trace.core_masks[2]}};
    struct agxw_g17_params_global gparams;
    CHECK(agxw_g17_params_build(&pid, agxw_profile_lookup(profile_id), &gparams) == 0, label);
    CHECK(gparams.chip_id == chip_id, label);
    if (board_j704)
        CHECK(gparams.max_frequency_khz == 1620000u, "J704 13-OPP top frequency 1620 MHz");

    CHECK(agxw_g17_boot_set_effort(boot, 0x8000u) == 0, label);
    struct agxw_g17_gpu_off_result off_r;
    CHECK(agxw_g17_boot_gpu_off(boot, &off_r) == 0, label);
    CHECK(boot->powered_off == 1u, label);

    sim_free_all(env);
    free(boot);
    free(env);
}

static void verify_agx3_dual_lifecycle(void)
{
    printf("[4/6] Running simulated-HW E2E lifecycle for Wave 3B & 4A (agxw_agx3 dual-ASC)...\n");
    run_one_agx3("T8140 A18 Pro G17P",  AGXW_PROFILE_T8140,   0x8140u, 'P', 1u, 0u, 0u,
                 0x0a001000u, 0x00010106u, 0x3fu, 0u, 0u, AGXW_G17_ROLE_GFX, 0);
    run_one_agx3("J704 M5 MBP 14\"",    AGXW_PROFILE_J704,    0x8142u, 'G', 0u, 1u, 0u,
                 0x0b021000u, 0x0001010au, 0x3ffu, 0u, 0u, AGXW_G17_ROLE_GFX1, 1);
    run_one_agx3("T6050 M5 Pro J714",   AGXW_PROFILE_T6050_S, 0x6050u, 'S', 0u, 0u, 1u,
                 0x0b031000u, 0x0001020au, 0xfffffu, 0u, 0u, AGXW_G17_ROLE_GFX, 1);
    run_one_agx3("T6050 M5 Max J716C",  AGXW_PROFILE_T6050_C, 0x6050u, 'C', 0u, 0u, 1u,
                 0x0b041000u, 0x0001040au, 0xffffffffu, 0xffu, 0u, AGXW_G17_ROLE_GFX, 1);
    run_one_agx3("T6050 M5 Ultra J775D", AGXW_PROFILE_T6050_D, 0x6050u, 'D', 0u, 0u, 1u,
                 0x0b061000u, 0x0002040au, 0xffffffffu, 0xffffffffu, 0xffffu, AGXW_G17_ROLE_GFX, 1);
    printf("  PASS: T8140 (A18 Pro), J704 (M5 MBP 13-OPP), T6050 Pro/Max/Ultra (M5_GRAPH) booted & powered off\n");
}

/* ============================================================================
 * Suite 5: Wave 4B — agxw_g16x Full Lifecycle (T6040 M4 Pro & T6041 M4 Max)
 * ============================================================================ */

static int g16x_recovery_cb_ran = 0;
static void g16x_on_halted(void *ctx)
{
    struct sim_env *env = (struct sim_env *)ctx;
    g16x_recovery_cb_ran = 1;
    struct agxw_g16x_boot_state *st = agxw_g16x_state(env->boot);
    if (st) {
        uint8_t *statb = (uint8_t *)st->cluster.cpu + AGXW_G16X_STATUS_B_OFF;
        /* Firmware transitions recovery state -> 3 (ready to resume) after host clears queues. */
        st32_le(statb, AGXW_G16X_STATB_RECOVERY_STATE, 3u);
    }
}

static void build_minimal_render_uapi(uint8_t out[512], size_t *out_len)
{
    memset(out, 0, 512u);
    struct ntasi_kmd_uapi_cmd_render r;
    memset(&r, 0, sizeof(r));
    r.vdm_ctrl_stream_base = UINT64_C(0x1000018000);
    r.isp_scissor_base = UINT64_C(0x1100000100);
    r.isp_dbias_base = UINT64_C(0x1100000200);
    r.width_px = 256u;
    r.height_px = 256u;
    r.layers = 1u;
    r.utile_width_px = 32u;
    r.utile_height_px = 32u;
    r.samples = 1u;
    r.sample_size_B = 4u;
    r.bg.usc = 0x100u;
    r.bg.rsrc_spec = 0x100u;
    r.eot.usc = 0x200u;
    r.eot.rsrc_spec = 0x100u;
    r.partial_bg.usc = 0x300u;
    r.partial_bg.rsrc_spec = 0x100u;
    r.partial_eot.usc = 0x400u;
    r.partial_eot.rsrc_spec = 0x100u;
    r.isp_bgobjdepth = 0x3f800000u;
    CHECK(sizeof(r) <= 512u, "ntasi_kmd_uapi_cmd_render size");
    memcpy(out, &r, sizeof(r));
    *out_len = sizeof(r);
}

static void build_minimal_compute_uapi(uint8_t out[256], size_t *out_len)
{
    struct ntasi_kmd_uapi_cmd_compute c;
    memset(&c, 0, sizeof(c));
    c.cdm_ctrl_stream_base = UINT64_C(0x4000020000);
    c.cdm_ctrl_stream_end = UINT64_C(0x4000020040);
    CHECK(sizeof(c) <= 256u, "ntasi_kmd_uapi_cmd_compute size");
    memcpy(out, &c, sizeof(c));
    *out_len = sizeof(c);
}

static void run_one_g16x(const char *label, uint32_t profile_id, uint32_t chip_id,
                         uint32_t id_ver, uint32_t id_c1, uint32_t m0, uint32_t m1,
                         uint32_t expect_clusters, uint32_t expect_ta_mode_1)
{
    struct sim_env *env = (struct sim_env *)calloc(1u, sizeof(*env));
    struct agxw_g17_boot *boot = (struct agxw_g17_boot *)calloc(1u, sizeof(*boot));
    struct agxw_g17_job *job = (struct agxw_g17_job *)calloc(1u, sizeof(*job));
    struct agxw_g17_boot_ops ops;
    struct agxw_g17_boot_config cfg;
    CHECK(env && boot && job, label);

    sim_init_env(env, SIM_ENG_G16X, chip_id, id_ver, id_c1, 0u, m0, m1, 0u,
                 UINT64_C(0x10000000000), &ops, &cfg);
    env->boot = boot;
    env->job = job;
    cfg.is_g16x = 1u;
    cfg.idle_off_us = 100000u;

    /* 1. Boot */
    int rc = agxw_g17_boot_run(boot, &ops, &cfg);
    if (rc != AGXW_G17_BOOT_OK) {
        fprintf(stderr, "FAIL g16x boot %s: rc=%d stage=%u detail=0x%llx\n",
                label, rc, boot->trace.stage, (unsigned long long)boot->trace.detail);
        exit(1);
    }
    struct agxw_g16x_boot_state *st = agxw_g16x_state(boot);
    CHECK(boot->running == 1u && st != NULL, label);
    CHECK(st->chip_id == chip_id && st->num_clusters == expect_clusters &&
              st->ta_mode_1 == expect_ta_mode_1,
          label);

    /* 2. Live GET_PARAMS -> Mesa AGX_CHIP_G17P */
    struct agxw_g17_params_identity pid = {
        boot->trace.id_version, boot->trace.id_counts_1,
        {boot->trace.core_masks[0], boot->trace.core_masks[1], boot->trace.core_masks[2]}};
    struct agxw_g17_params_global gparams;
    CHECK(agxw_g17_params_build(&pid, agxw_profile_lookup(profile_id), &gparams) == 0, label);
    struct drm_asahi_params_global drm;
    memset(&drm, 0, sizeof(drm));
    memcpy(&drm, &gparams, sizeof(gparams));
    CHECK(agx_chip_from_params(&drm) == AGX_CHIP_G17P && agx_params_driver_supported(&drm), label);

    /* 3. Open job session -> verifies KSM QID 0 (TA) & QID 1 (3D) host-port 0x4090/0x4098 */
    struct agxw_g17_job_ops jops;
    memset(&jops, 0, sizeof(jops));
    jops.context = env;
    jops.allocate = sim_job_alloc;
    jops.flags = AGXW_G17_JOB_ZEROED;

    struct agxw_g17_job_vm jvm;
    memset(&jvm, 0, sizeof(jvm));
    jvm.context = 5u;
    jvm.ttb0 = env->lower_root_pa | 1u;
    jvm.ttb1 = env->pagetables_pa | 1u;

    uint8_t render_cmd[512];
    size_t render_len = 0u;
    build_minimal_render_uapi(render_cmd, &render_len);

    rc = agxw_g17_job_open(job, boot, &jops, env->data_gfx, &jvm, render_cmd, render_len);
    CHECK(rc == AGXW_G17_JOB_OK, "agxw_g16x_job_open");
    CHECK(env->ksm_host_port_writes == 2u && (env->ksm_running[0] & 0x3u) == 0x3u,
          "QID 0 (TA) and QID 1 (3D) registered via SGX KSM host-port 0x4090/0x4098");

    /* 4. Submit render + inject live TVB grow event + retire */
    env->inject_tvb_grow_once = 1u;
    rc = agxw_g17_job_submit(job, render_cmd, render_len, UINT64_C(0x101), NULL);
    CHECK(rc == AGXW_G17_JOB_OK, "agxw_g16x_job_submit render");
    CHECK(env->work_doorbells == 2u, "TA + 3D work doorbells (0x83) rung");

    uint64_t retired_tag = 0u;
    rc = agxw_g17_job_service(job, &retired_tag);
    CHECK(rc == 2 && retired_tag == UINT64_C(0x101), "render retired with exact tag");
    CHECK(st->power_assert_tally == 1u && env->devctl_doorbells == 1u,
          "EVENT_TAG_TVB_GROW drained, DevCtl TVB_GROW_REPLY sent, power_assert_tally incremented");

    /* 5. Submit compute -> lazy QID 2 KSM registration -> retire */
    uint8_t cmp_cmd[256];
    size_t cmp_len = 0u;
    build_minimal_compute_uapi(cmp_cmd, &cmp_len);
    rc = agxw_g17_job_submit_compute(job, cmp_cmd, cmp_len, UINT64_C(0x202));
    CHECK(rc == AGXW_G17_JOB_OK, "agxw_g16x_job_submit_compute");
    CHECK(env->ksm_host_port_writes == 3u && (env->ksm_running[0] & 0x7u) == 0x7u,
          "lazy QID 2 (Compute) registered via SGX KSM host-port");

    retired_tag = 0u;
    rc = agxw_g17_job_service(job, &retired_tag);
    CHECK(rc == 2 && retired_tag == UINT64_C(0x202), "compute retired with exact tag");

    /* 6. Same-boot recovery (state 1 -> callback -> 2 -> 3 -> 0) + post-recovery render */
    g16x_recovery_cb_ran = 0;
    CHECK(agxw_g16x_boot_recover(boot, 1, g16x_on_halted, env) == 0, "agxw_g16x_boot_recover");
    CHECK(g16x_recovery_cb_ran == 1 && st->recoveries_ok == 1u && env->recovery_doorbells == 1u,
          "recovery handshake completed");
    CHECK(agxw_g16x_job_recover(job) == 0, "agxw_g16x_job_recover");

    rc = agxw_g17_job_submit(job, render_cmd, render_len, UINT64_C(0x303), NULL);
    CHECK(rc == AGXW_G17_JOB_OK, "post-recovery render submit");
    retired_tag = 0u;
    rc = agxw_g17_job_service(job, &retired_tag);
    CHECK(rc == 2 && retired_tag == UINT64_C(0x303), "post-recovery render retired");

    /* 7. Effort update + clean gpu_off */
    CHECK(agxw_g17_boot_set_effort(boot, 0xc000u) == 0 && st->last_effort == 0xc000u,
          "agxw_g16x_boot_set_effort");
    struct agxw_g17_gpu_off_result off_r;
    CHECK(agxw_g17_boot_gpu_off(boot, &off_r) == 0 && boot->powered_off == 1u,
          "agxw_g16x_boot_gpu_off");

    sim_free_all(env);
    free(job);
    free(boot);
    free(env);
}

static void verify_g16x_full_lifecycle(void)
{
    printf("[5/6] Running full simulated-HW E2E lifecycle for Wave 4B (agxw_g16x T6040/T6041 + T6032 refusal)...\n");
    run_one_g16x("T6040 M4 Pro G16S", AGXW_PROFILE_T6040, 0x6040u, 0x0a031000u, 0x0001020au,
                 0xfffffu, 0u, 2u, 0u);
    run_one_g16x("T6041 M4 Max G16C", AGXW_PROFILE_T6041, 0x6041u, 0x0a041000u, 0x0001040au,
                 0xffffffffu, 0xffu, 4u, 1u);

    /* Explicit T6032 refusal in agxw_g16x_boot_run */
    struct sim_env *env = (struct sim_env *)calloc(1u, sizeof(*env));
    struct agxw_g17_boot *boot = (struct agxw_g17_boot *)calloc(1u, sizeof(*boot));
    struct agxw_g17_boot_ops ops;
    struct agxw_g17_boot_config cfg;
    sim_init_env(env, SIM_ENG_G16X, 0u, 0x07061000u, 0x0002040au, 0u, 0xffffffffu, 0xffffffffu,
                 0xffffu, UINT64_C(0x10000000000), &ops, &cfg);
    env->boot = boot;
    cfg.is_g16x = 1u;
    CHECK(agxw_g17_boot_run(boot, &ops, &cfg) == AGXW_G17_BOOT_ERR_IDENTITY,
          "T6032 refused in agxw_g16x_boot_run");
    sim_free_all(env);
    free(boot);
    free(env);
    printf("  PASS: T6040 (M4 Pro) & T6041 (M4 Max 40-core ta_mode_1) full boot->KSM->render->TVB-grow->compute->recover->off + T6032 refusal\n");
}

/* ============================================================================
 * Suite 6: Multi-SoC Unified _CRS Validator (agxw_multi_unified_resources)
 * ============================================================================ */

static int sim_no_ram_overlap(void *ctx, uint64_t base, uint64_t bytes)
{
    (void)ctx;
    /* Simulated OS RAM occupies [0x100_0000_0000, 0x100_1000_0000). */
    uint64_t ram_s = UINT64_C(0x10000000000);
    uint64_t ram_e = UINT64_C(0x10010000000);
    return (base < ram_e && ram_s < base + bytes) ? 1 : 0;
}

static void verify_multi_unified_resources(void)
{
    printf("[6/6] Verifying agxw_multi_unified_resources across single-ASC & dual-ASC SoCs...\n");
    struct agxw_unified_resource mem[AGXW_UNIFIED_POOL_RESOURCES];
    struct agxw_unified_inventory inv;
    struct agxw_unified_resource pool;
    uint32_t has_pool = 0u;

    /* 1. Single-ASC 39/40 (T8112 M2): 2 MMIO + 7 carveouts + 7 display */
    memset(mem, 0, sizeof(mem));
    mem[0] = (struct agxw_unified_resource){UINT64_C(0x204000000), 0x1000000u, 0u};
    mem[1] = (struct agxw_unified_resource){UINT64_C(0x206400000), 0x40000u, 0u};
    for (uint32_t i = 0u; i < 7u; i++)
        mem[2u + i] = (struct agxw_unified_resource){
            UINT64_C(0x900000000) + (uint64_t)i * 0x100000u, 0x40000u,
            AGXW_UNIFIED_MEMORY_CACHEABLE};
    for (uint32_t i = 0u; i < 7u; i++)
        mem[9u + i] = (struct agxw_unified_resource){
            UINT64_C(0x230000000) + (uint64_t)i * 0x100000u, 0x4000u, 0u};
    CHECK(agxw_multi_unified_resources(mem, 16u, 2u, 1, 40u, sim_no_ram_overlap, NULL, &inv,
                                       &pool, &has_pool) == 0 && has_pool == 0u,
          "single-ASC 40-bit T8112 resources accepted");

    /* Negative: DRAM above 40-bit OAS refused */
    mem[2].start = UINT64_C(0x10100000000);
    CHECK(agxw_multi_unified_resources(mem, 16u, 2u, 1, 40u, sim_no_ram_overlap, NULL, &inv,
                                       &pool, &has_pool) == -3,
          "DRAM above 40-bit OAS refused");

    /* 2. Dual-ASC 42/42 (T6050 M5 Ultra) with 17th WriteCombining local pool */
    memset(mem, 0, sizeof(mem));
    mem[0] = (struct agxw_unified_resource){UINT64_C(0x404000000), 0x1000000u, 0u};
    mem[1] = (struct agxw_unified_resource){UINT64_C(0x406400000), 0x40000u, 0u};
    mem[2] = (struct agxw_unified_resource){UINT64_C(0x406500000), 0x40000u, 0u};
    for (uint32_t i = 0u; i < 6u; i++)
        mem[3u + i] = (struct agxw_unified_resource){
            UINT64_C(0x11000000000) + (uint64_t)i * 0x200000u, 0xc0000u,
            AGXW_UNIFIED_MEMORY_CACHEABLE};
    for (uint32_t i = 0u; i < 7u; i++)
        mem[9u + i] = (struct agxw_unified_resource){
            UINT64_C(0x430000000) + (uint64_t)i * 0x100000u, 0x4000u, 0u};
    mem[16] = (struct agxw_unified_resource){
        UINT64_C(0x12000000000), UINT64_C(256) << 20, AGXW_UNIFIED_MEMORY_COMBINEDWRITE};
    CHECK(agxw_multi_unified_resources(mem, 17u, 3u, 0, 42u, sim_no_ram_overlap, NULL, &inv,
                                       &pool, &has_pool) == 0 && has_pool == 1u &&
              pool.length == (UINT64_C(256) << 20),
          "dual-ASC 42-bit T6050 + 256 MiB WC local pool accepted");

    /* Negative: carveout overlapping simulated OS RAM refused */
    mem[3].start = UINT64_C(0x10000100000);
    CHECK(agxw_multi_unified_resources(mem, 17u, 3u, 0, 42u, sim_no_ram_overlap, NULL, &inv,
                                       &pool, &has_pool) == -3,
          "OS-RAM overlap refused");
    printf("  PASS: single-ASC & dual-ASC multi-SoC _CRS validation + OAS/RAM-overlap negative guards\n");
}

int main(void)
{
    verify_all_21_profiles_and_mesa();
    verify_g14_v27_2_lifecycle();
    verify_g15_lifecycle();
    verify_agx3_dual_lifecycle();
    verify_g16x_full_lifecycle();
    verify_multi_unified_resources();
    printf("ALL MULTI-GPU (21 PROFILES / 5 ENGINES + T6032 REFUSAL) E2E CHECKS PASSED!\n");
    return 0;
}
