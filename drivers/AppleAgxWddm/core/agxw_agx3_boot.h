/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G17_BOOT_H
#define AGXW_G17_BOOT_H
/*
 * J813 (T8142, G17, firmware 25G76 / RTKit-3255.160.4) two-processor GPU
 * firmware startup, polled and WDK-free.
 *
 * Original C written from the public Linux M5 backend at
 * e50ba38b24140fc0751b811ea093c8f843bcec76 (drivers/gpu/drm/asahi/m5/
 * live_boot.rs, provider.rs, fw_msg.rs, resources.rs; mmu.rs; regs.rs;
 * drivers/soc/apple/mailbox.c and rtkit.c), dual-licensed, MIT option used.
 * See integration/agx-wddm-g17-boot/README.md and FAILURE-MODEL.md.
 *
 * The sequence is Linux's: power, identity, UAT prepare (handoff, TTBAT,
 * driver-owned lower root, crash-log views), PMGR boot control, GFX1 then GFX
 * CPU start + RTKit boot, root adoption, graph build/bind, root confirmation,
 * secondary-root mirror, G17 gating, initdata doorbells GFX1 then GFX,
 * power-transition-end GFX then GFX1, idle-policy retirement.
 *
 * There is no interrupt. Every mailbox is polled and every wait is bounded.
 * Once either CPU has been started, failure stops the CPUs (GFX then GFX1)
 * and RETAINS every allocation and mapping: a stop request is not proof of
 * DMA quiescence. Nothing here ever frees firmware-visible memory.
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_graph.h"
#include "agxw_kernel_uat.h"
#include "agxw_kmd_wait.h"
#include "agxw_g16_boot.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_G17_ROLE_GFX 0u
#define AGXW_G17_ROLE_GFX1 1u
#define AGXW_G17_ROLES 2u

/* Fixed J813 windows (public t8142-j813-gpu.dtsi and mailbox.c). */
#define AGXW_G17_SGX_BASE UINT64_C(0x580000000)
#define AGXW_G17_SGX_SIZE UINT64_C(0x1000000)
#define AGXW_G17_GFX_WRAPPER_BASE UINT64_C(0x582600000)
#define AGXW_G17_GFX1_WRAPPER_BASE UINT64_C(0x582e00000)
#define AGXW_G17_WRAPPER_SIZE UINT64_C(0x88000)

/* Fixed J516c (T6031, G15C, 26B123) windows (GPUF.asl indices 0..1). */
#define AGXW_G15C_SGX_BASE UINT64_C(0x408000000)
#define AGXW_G15C_SGX_SIZE UINT64_C(0x2000000)
#define AGXW_G15C_ASC_BASE UINT64_C(0x40a400000)
#define AGXW_G15C_ASC_SIZE UINT64_C(0x6c000)

/* Fixed J514s (T6030, G15S, 26C60) windows (GPUF.asl indices 0..1). */
#define AGXW_G15S_SGX_BASE UINT64_C(0x290000000)
#define AGXW_G15S_SGX_SIZE UINT64_C(0x2000000)
#define AGXW_G15S_ASC_BASE UINT64_C(0x292400000)
#define AGXW_G15S_ASC_SIZE UINT64_C(0x6c000)

/* Firmware segment sizes for J516c 26B123 (RTKit-3514.41.1). */
#define AGXW_G15C_TEXT_SIZE UINT64_C(0x60000)
#define AGXW_G15C_DATA_SIZE UINT64_C(0x12c000)
#define AGXW_G15C_SHARED_RO_SIZE UINT64_C(0x8000)
#define AGXW_G15C_HANDOFF_MIN UINT64_C(0x648)
#define AGXW_G15C_TTBS_MIN UINT64_C(0x400)
#define AGXW_G15C_PAGETABLES_MIN UINT64_C(0x40000)
#define AGXW_G15C_SHARED_L2_MIN UINT64_C(0x4000)

/* Firmware DATA sizes the 25G76 firmware runs with (live_boot.rs). */
#define AGXW_G17_DATA_SIZE_GFX UINT64_C(0x134000)
#define AGXW_G17_DATA_SIZE_GFX1 UINT64_C(0x130000)
#define AGXW_G17_CRASH_LOG_OFFSET UINT64_C(0xa0000)
/* GPU firmware 26B123 (common26, macOS 27.2 layout) and 26C60/26C62 (macOS 27.3
 * layout, where GFX1 __DATA grew by 1 page to 0xb8000 and J700 G17P GFX __DATA
 * grew by 1 page to 0xc4000), measured by the loader and gated by UEFI. */
#define AGXW_G17_DATA_SIZE_GFX_26B123 UINT64_C(0xc0000)
#define AGXW_G17_DATA_SIZE_GFX1_26B123 UINT64_C(0xb4000)
#define AGXW_G17_DATA_SIZE_GFX_26C62 UINT64_C(0xc0000)
#define AGXW_G17_DATA_SIZE_GFX1_26C62 UINT64_C(0xb8000)
#define AGXW_G17_DATA_SIZE_J700_GFX_26C62 UINT64_C(0xc4000)
#define AGXW_G17_CRASH_LOG_SIZE UINT64_C(0x8000)

/* Minimum region sizes (mmu.rs). */
#define AGXW_G17_HANDOFF_MIN UINT64_C(0x648)
#define AGXW_G17_TTBS_MIN UINT64_C(0x400)
#define AGXW_G17_PAGETABLES_MIN UINT64_C(0x44000)
#define AGXW_G17_SECONDARY_ROOT_OFFSET UINT64_C(0x40000)

/* Only the recovery classifier trace bit may be requested (live_boot.rs). */
#define AGXW_G17_TRACE_RECOVERY UINT32_C(0x200)
/* Power (0x1) and submission (0x2) classes: armed job probe only (T1). */
#define AGXW_G17_TRACE_POWER UINT32_C(0x1)
#define AGXW_G17_TRACE_SUBMISSION UINT32_C(0x2)
#define AGXW_G17_TRACE_ALLOWED (AGXW_G17_TRACE_RECOVERY | AGXW_G17_TRACE_POWER | AGXW_G17_TRACE_SUBMISSION)
/* GFX1 utilization controller (shared +0x5d68 / +0x5dcc perf_tgt_utilization,
 * +0x5d70 perf_boost_min_util): native 74/90/74, no-boost 100/100/100. */
#define AGXW_G17_PERF_NATIVE 0u
#define AGXW_G17_PERF_NO_BOOST 1u

enum agxw_g17_window {
    AGXW_G17_WINDOW_SGX = 0,
    AGXW_G17_WINDOW_GFX = 1,
    AGXW_G17_WINDOW_GFX1 = 2,
    AGXW_G17_WINDOWS = 3,
    /* G18G (T8152) additional windows: disjoint 0x80 post-office mailboxes and
     * 0x100 PMGR2 PSD blocks (AGXW_G17_WINDOWS stays 3 for G17/G15/G14 callers). */
    AGXW_G18_WINDOW_MBOX_GFX = 3,
    AGXW_G18_WINDOW_MBOX_GFX1 = 4,
    AGXW_G18_WINDOW_PSD_SGX = 5,
    AGXW_G18_WINDOW_PSD_GFX = 6,
    AGXW_G18_WINDOW_PSD_GFX1 = 7,
    AGXW_G18_WINDOWS = 8
};

enum agxw_g17_region {
    AGXW_G17_REGION_HANDOFF = 0,
    AGXW_G17_REGION_TTBS = 1,
    AGXW_G17_REGION_PAGETABLES = 2,
    AGXW_G17_REGION_SHARED_L2 = 3,
    AGXW_G17_REGION_DATA_GFX = 4,
    AGXW_G17_REGION_DATA_GFX1 = 5,
    AGXW_G17_REGIONS = 6
};

/* A bootloader-reserved region: host physical address, size and a cacheable
 * CPU view (NULL for the DATA regions, which this code never dereferences). */
struct agxw_g17_memory_region {
    uint64_t physical;
    uint64_t size;
    uint8_t *cpu;
};

enum agxw_g17_stage {
    AGXW_G17_STAGE_NONE = 0,
    AGXW_G17_STAGE_ADMIT,
    AGXW_G17_STAGE_POWER,
    AGXW_G17_STAGE_IDENTITY,
    AGXW_G17_STAGE_UAT_PREPARE,
    AGXW_G17_STAGE_PMGR_BOOT_CONTROL,
    AGXW_G17_STAGE_CPU_START_GFX1,
    AGXW_G17_STAGE_RTKIT_GFX1,
    AGXW_G17_STAGE_CPU_START_GFX,
    AGXW_G17_STAGE_RTKIT_GFX,
    AGXW_G17_STAGE_ADOPT_ROOTS,
    AGXW_G17_STAGE_GRAPH_BUILD,
    AGXW_G17_STAGE_GRAPH_BIND,
    AGXW_G17_STAGE_CONFIRM_ROOTS,
    AGXW_G17_STAGE_MIRROR_ROOT,
    AGXW_G17_STAGE_GATING,
    AGXW_G17_STAGE_INITDATA_GFX1,
    AGXW_G17_STAGE_INITDATA_GFX,
    AGXW_G17_STAGE_OPENINGS,
    AGXW_G17_STAGE_IDLE_POLICY,
    AGXW_G17_STAGE_RUNNING
};

enum agxw_g17_boot_result {
    AGXW_G17_BOOT_OK = 0,
    AGXW_G17_BOOT_ERR_ARGUMENT = -1,
    AGXW_G17_BOOT_ERR_STATE = -2,
    AGXW_G17_BOOT_ERR_REGION = -3,
    AGXW_G17_BOOT_ERR_POWER = -4,
    AGXW_G17_BOOT_ERR_IDENTITY = -5,
    AGXW_G17_BOOT_ERR_UAT = -6,
    AGXW_G17_BOOT_ERR_BOOT_CONTROL = -7,
    AGXW_G17_BOOT_ERR_TRANSPORT = -8,
    AGXW_G17_BOOT_ERR_PROTOCOL = -9,
    AGXW_G17_BOOT_ERR_TIMEOUT = -10,
    AGXW_G17_BOOT_ERR_CRASHED = -11,
    AGXW_G17_BOOT_ERR_ROOTS = -12,
    AGXW_G17_BOOT_ERR_GRAPH = -13,
    AGXW_G17_BOOT_ERR_REPORT = -14,
    AGXW_G17_BOOT_ERR_BUSY = -15,
    AGXW_G17_BOOT_ERR_DMA = -16
};

/* Platform callbacks. All run at PASSIVE level in the driver. */
struct agxw_g17_boot_ops {
    void *context;
    uint32_t (*read32)(void *context, uint32_t window, uint32_t offset);
    void (*write32)(void *context, uint32_t window, uint32_t offset, uint32_t value);
    uint64_t (*read64)(void *context, uint32_t window, uint32_t offset);
    void (*write64)(void *context, uint32_t window, uint32_t offset, uint64_t value);
    /* Sleep at least `us` microseconds (may yield). */
    void (*sleep_us)(void *context, uint32_t us);
    /* Busy-wait `us` microseconds (PMGR transitions are 1 us steps). */
    void (*stall_us)(void *context, uint32_t us);
    /* The architectural counter (the KMD reads CNTPCT_EL0). Its rate is
     * config.counter_hz: 24 MHz on earlier Apple silicon, 1 GHz on the J813
     * guest (COUNTER-RATE-FAILURES.md). */
    uint64_t (*counter)(void *context);
    /* Full system barrier (dsb sy) around shared-memory publication. */
    void (*barrier)(void *context);
    /* dsb sy; tlbi vmalle1os; dsb sy */
    void (*tlbi_all)(void *context);
    /* Coherent DMA for an RTKit system-endpoint request that names no address:
     * Linux answers with the physical address of dma_alloc_coherent(). Must
     * return zeroed, physically contiguous, never-freed memory. */
    int (*alloc_dma)(void *context, uint32_t role, uint8_t endpoint, uint64_t size,
                     uint64_t *physical);
    /* Optional ASID-scoped invalidation: dsb sy; tlbi aside1os, asid<<48;
     * dsb sy; isb. When NULL, callers fall back to tlbi_all. */
    void (*tlbi_asid)(void *context, uint32_t asid);
    /* Optional ISR-owned I2A FIFO consumer (Pillar 1 hardware completion IRQ).
     * When non-NULL, rx_fill() pops messages exclusively through rx_pop()
     * (backed by the DIRQL ISR's lock-free SPSC ring) and never reads hardware
     * I2A_CONTROL/I2A_RECV0/I2A_RECV1 unsynchronized. Returns 1 if a message
     * was popped into (*low, *high), 0 if empty. */
    int (*rx_pop)(void *context, uint32_t role, uint64_t *low, uint64_t *high);
    /* Optional power-gate hook for DIRQL ISR gating: called with powered_on=1
     * right after PMGR GPX+GFX reach PS_ACTIVE (before CPU_START_GFX1), and
     * with powered_on=0 right after stop_confirm confirms both CPUs stopped
     * and BEFORE power_off_domain(PMGR_GFX). */
    void (*on_power_state)(void *context, uint32_t powered_on);
    /* Optional data-cache clean to Point of Coherency (`dc cvac` + `dsb sy`).
     * Required on T6031 G15C where the GPU UAT table walker does not snoop CPU
     * caches (Linux asahi mmu.rs clean_poc: true). NULL-safe on snooping SoCs. */
    void (*clean_poc)(void *context, const void *ptr, size_t len);
    /* Optional atomic 128-bit MMIO pair access (`ldp`/`stp`) for T8152 G18G
     * ASCWrap-v8 post-office mailbox windows. NULL on non-G18G SoCs. */
    void (*read128)(void *context, uint32_t window, uint32_t offset, uint64_t *lo, uint64_t *hi);
    void (*write128)(void *context, uint32_t window, uint32_t offset, uint64_t lo, uint64_t hi);
};

struct agxw_g17_boot_config {
    struct agxw_g17_memory_region regions[AGXW_G17_REGIONS];
    /* Zeroed, driver-owned 16 KiB page for the lower kernel VM (TTBAT ttb0). */
    struct agxw_kernel_uat_page lower_root;
    /* Callbacks for the kernel UAT mapper. resolve_page must resolve the
     * PAGETABLES and SHARED_L2 regions and every table it allocated. */
    struct agxw_kernel_uat_ops uat_ops;
    /* Callbacks for the G17 graph's 15 allocations. */
    struct agxw_g17_ops graph_ops;
    uint32_t trace_flags; /* subset of AGXW_G17_TRACE_ALLOWED */
    uint32_t perf_policy; /* AGXW_G17_PERF_NATIVE or AGXW_G17_PERF_NO_BOOST (items P1-P3) */
    uint32_t idle_off_us; /* 0 = generated 1250 us; nonzero overrides RegionC + 0x7c4 (25G76) / 0x7c8 (common26) */
    /* CNTFRQ_EL0 as read by the platform, and the KMD's self-check: ops.counter
     * against KeQueryPerformanceCounter (qpc_hz) over AGXW_G17_CLOCK_WINDOWS
     * short windows, deltas only. The admit accepts a whole number of ticks
     * per microsecond, 1 to AGXW_G17_COUNTER_MAX_TICKS_PER_US, whose best
     * window (smallest disagreement) measures within half to double of it;
     * every wait deadline is then in that many ticks per microsecond. */
    uint64_t counter_hz;
    uint64_t qpc_hz;
    struct agxw_g17_clock_window {
        uint64_t counter_ticks; /* ops.counter delta over the window */
        uint64_t qpc_ticks;     /* KeQueryPerformanceCounter delta, same window */
    } counter_windows[5];
    /* 0 = J813 G17, 1 = T6031 G15C, 2 = T6030 G15S single-ASC boot & runtime
     * path (agxw_g15_boot.c / agxw_g15_job.c). */
    uint32_t is_g15c;
    /* Nonzero selects J313 T8103 G13G 26B131 (g14_v27_2) single-ASC boot &
     * runtime path (agxw_g14_v27_2_boot.c / agxw_g14_v27_2_job.c). */
    uint32_t is_g14_v27_2;
    /* Nonzero selects T8152 (J804/J873) G18G dual-ASC ASCWrap-v8/Post-Office
     * boot & runtime path (agxw_g18_boot.c / agxw_g18_job.c). */
    uint32_t is_g18g;
    uint32_t g18_26a428; /* 0 = 26B123 (macOS 27.2 default), 1 = 26A428 */
    uint32_t g18_opp_count; /* 0 = keep default table; 1..16 = patch live ADT OPPs */
    uint32_t g18_opp_freq_mhz[16];
    uint32_t g18_opp_core_mv[16];
    uint32_t g18_opp_sram_mv[16];
    struct agxw_g17_memory_region g15c_text;
    struct agxw_g17_memory_region g15c_shared_ro;
    /* Non-NULL selects J715 (T8132 G16G 25G83): the KMD's agx16 session
     * behind agxw_g16_boot.c. Checked before is_g15c, is_g14_v27_2, is_g18g
     * and is_g16x, which all stay 0 with it (as do the fields below). */
    const struct agxw_g16_backend *g16;
    /* Multi-GPU backend parameterization (default 0 preserves J813/J516c/J313/J804):
     *   chip_id:      0 = legacy default for the selected backend (0x8103/0x6031/0x8142/0x8152)
     *   chip_variant: T6050 variant byte (3='S', 4='C', 6='D'); 0 = auto from ID_VERSION
     *   is_g16x:      nonzero selects T6040/T6041 M4 Pro/Max single-ASC merged-root + HAL200 DUAL
     *   g17p_regs:    nonzero selects T8140 A18 Pro HAL200 register layout on dual-ASC agxw_agx3
     *   m5_graph:     nonzero selects T6050 M5 Pro/Max/Ultra M5_GRAPH + host-port 0x4090/98 + KSM
     *   board_j704:   nonzero selects J704 M5 MBP 14" 13-OPP board tuning on T8142 */
    uint32_t chip_id;
    uint32_t chip_variant;
    uint32_t is_g16x;
    uint32_t g17p_regs;
    uint32_t m5_graph;
    uint32_t board_j704;
    /* Nonzero selects macOS 27.3 (26C60/26C62, RTKit-3514.60.8+) firmware InitData
     * ABI (bumped ROOT ver_info + 4-byte forced-idle timeout slot in HwDataA).
     * Auto-detected from g15c_text +0x200 header on single-ASC chips and from
     * DATA segment sizes on G17G/G17P/G18G. */
    uint32_t fw_v27_3;
};

/* Detect macOS 27.3 (26C60/26C62, RTKit 3514.60.x or newer) from the +0x200
 * image-info header in any Apple AGX firmware __TEXT carveout. Returns 1 for
 * 27.3+, 0 otherwise. WDK-free and strict-alignment safe. */
static inline uint32_t agxw_g17_fw_text_is_v27_3(const uint8_t *text, uint64_t size)
{
    uint32_t magic, ver, rtk_off;
    uint64_t max_scan, i;

    if (text == NULL || size < 0x210u)
        return 0u;
    magic = (uint32_t)text[0x204] | ((uint32_t)text[0x205] << 8) |
            ((uint32_t)text[0x206] << 16) | ((uint32_t)text[0x207] << 24);
    ver = (uint32_t)text[0x208] | ((uint32_t)text[0x209] << 8) |
          ((uint32_t)text[0x20a] << 16) | ((uint32_t)text[0x20b] << 24);
    rtk_off = (uint32_t)text[0x20c] | ((uint32_t)text[0x20d] << 8) |
              ((uint32_t)text[0x20e] << 16) | ((uint32_t)text[0x20f] << 24);
    if (magic != UINT32_C(0x64697575) || ver != 5u || (uint64_t)rtk_off >= size)
        return 0u;

    max_scan = size - (uint64_t)rtk_off;
    if (max_scan > 128u)
        max_scan = 128u;
    for (i = 0u; i + 7u < max_scan && text[rtk_off + i] != 0u; i++) {
        if (text[rtk_off + i] == (uint8_t)'-' &&
            text[rtk_off + i + 1u] == (uint8_t)'3' &&
            text[rtk_off + i + 2u] == (uint8_t)'5' &&
            text[rtk_off + i + 3u] == (uint8_t)'1' &&
            text[rtk_off + i + 4u] == (uint8_t)'4' &&
            text[rtk_off + i + 5u] == (uint8_t)'.') {
            uint32_t minor = 0u;
            uint64_t j = i + 6u;
            if (j >= max_scan || text[rtk_off + j] < (uint8_t)'0' ||
                text[rtk_off + j] > (uint8_t)'9')
                return 0u;
            while (j < max_scan && text[rtk_off + j] >= (uint8_t)'0' &&
                   text[rtk_off + j] <= (uint8_t)'9') {
                minor = minor * 10u + (uint32_t)(text[rtk_off + j] - (uint8_t)'0');
                j++;
            }
            return minor >= 60u ? 1u : 0u;
        }
    }
    return 0u;
}

/* Waits measured in time (stage B, waits design 1a-1j). Deadlines are read on
 * ops.counter from each wait's own origin; the iteration backstop (100 times
 * the iterations the deadline needs at the nominal step) only bounds a
 * counter that does not advance, and reports AGXW_G17_WAIT_BACKSTOP(). */
#define AGXW_G17_COUNTER_MAX_TICKS_PER_US 1000u   /* 1 GHz (Armv8.6 and later) */
#define AGXW_G17_CLOCK_WINDOWS 5u
/* The self-check catches a unit error (24 MHz against 1 GHz is a factor of
 * 41.7), not drift: the trapped CNTPCT the boot reads includes the
 * hypervisor's stolen time, which CNTVCT (and so, likely, QPC) excludes, so
 * one window can legitimately run fast. Best of five windows, accepted within
 * half to double the reported rate. */
/* Deadlines are 32-bit microseconds (boot) and 32-bit milliseconds (job and
 * compute budgets): their products with the tick rate fit in 64 bits. */
_Static_assert((uint64_t)UINT32_MAX * AGXW_G17_COUNTER_MAX_TICKS_PER_US * 1000u <= UINT64_MAX / 2u,
               "deadline products fit in 64 bits at the highest tick rate");

/* The admit's clock decision, kept for the KMD to persist on every boot run
 * as AgxwCounterCheck (REG_BINARY, driver key; not the older, different
 * value AgxwClocks). Counts and rates only. */
#define AGXW_G17_CLOCK_MAGIC UINT32_C(0x4b373147) /* 'G17K' */
#define AGXW_G17_CLOCK_VERSION 1u
enum agxw_g17_clock_check {
    AGXW_G17_CLOCK_UNCHECKED = 0,    /* the admit has not run */
    AGXW_G17_CLOCK_OK = 1,
    AGXW_G17_CLOCK_UNSUPPORTED = 2,  /* not a whole 1..1000 ticks per microsecond */
    AGXW_G17_CLOCK_NOT_MEASURED = 3, /* the KMD's self-check gave no rate */
    AGXW_G17_CLOCK_MISMATCH = 4      /* measured rate off the reported one */
};
struct agxw_g17_clock_record {
    uint32_t magic, version, bytes, check;
    uint64_t counter_hz;    /* reported (CNTFRQ_EL0) */
    uint64_t measured_hz;   /* the best window's rate, 0 = none valid */
    uint32_t ticks_per_us;  /* admitted, 0 when refused */
    uint32_t best_window;   /* index, or UINT32_MAX */
    uint64_t qpc_hz;
    struct agxw_g17_clock_window windows[AGXW_G17_CLOCK_WINDOWS]; /* raw, every window */
};
_Static_assert(sizeof(struct agxw_g17_clock_record) == 128u, "AgxwCounterCheck layout");

#define AGXW_G17_WAIT_BACKSTOP(cls, detail)                                                    \
    (UINT64_C(0xB5C0000000000000) | ((uint64_t)(cls) << 40) |                                 \
     ((uint64_t)(detail) & UINT64_C(0xffffffffff)))
enum agxw_g17_wait_class {
    AGXW_G17_WAIT_TX_BOOT = 0,   /* 1a: outbound FIFO full while booting, 12 s */
    AGXW_G17_WAIT_TX_RUN = 1,    /* 1a: outbound FIFO full once running, 1.5 s */
    AGXW_G17_WAIT_EPMAP = 2,     /* 1b: RTKit EPMAP, 25 s */
    AGXW_G17_WAIT_IOP = 3,       /* 1c: IOP power ACK, 25 s */
    AGXW_G17_WAIT_AP = 4,        /* 1d: AP power ACK, 25 s */
    AGXW_G17_WAIT_INITDATA = 5,  /* 1e: initdata ACK, 5 s */
    AGXW_G17_WAIT_COUNTERS = 6,  /* 1f: opening and idle-policy counters, 25 s */
    AGXW_G17_WAIT_POWER = 7,     /* 1g: PMGR power state, 5 ms */
    AGXW_G17_WAIT_HANDOFF = 8,   /* 1j: handoff lock spin, 20 ms */
    AGXW_G17_WAIT_RETAINED = 9,  /* 1h: retained-stop ASC readback, 2.5 s */
    AGXW_G17_WAIT_READBACK = 10, /* 1i: fault readback, 2.5 s */
    AGXW_G17_WAIT_CLASSES = 11
};
#define AGXW_G17_WAIT_SLOTS 12u
/* Durations in microseconds and counts only, never an address. A maximum is
 * kept for the life of the boot object; a timeout keeps its last elapsed time. */
struct agxw_g17_wait_record {
    uint32_t max_us[AGXW_G17_WAIT_SLOTS];     /* longest wait that ended with its condition */
    uint32_t timeout_us[AGXW_G17_WAIT_SLOTS]; /* elapsed at the last expiry, 0 = none */
    uint32_t waits[AGXW_G17_WAIT_SLOTS];      /* waits that ended with their condition */
    uint32_t timeouts[AGXW_G17_WAIT_SLOTS];   /* expiries (deadline or backstop) */
    uint32_t backstops[AGXW_G17_WAIT_SLOTS];  /* expiries by the iteration backstop */
};

/* COUNTER-RATE-FAILURES.md: every wait's figures on SUCCESS as well as on expiry,
 * persisted by the KMD with the trace as AgxwWaits (REG_BINARY, driver key;
 * the trace keeps its v3 layout). Per class, the last wait's elapsed time,
 * polls and end, and the most polls any wait of the class took. */
#define AGXW_G17_WAITS_MAGIC UINT32_C(0x57373147) /* 'G17W' */
#define AGXW_G17_WAITS_VERSION 1u
enum agxw_g17_wait_end {
    AGXW_G17_WAIT_END_NONE = 0,
    AGXW_G17_WAIT_END_CONDITION = 1,
    AGXW_G17_WAIT_END_DEADLINE = 2,
    AGXW_G17_WAIT_END_BACKSTOP = 3
};
struct agxw_g17_waits_record {
    uint32_t magic, version, bytes, slots;
    uint32_t last_us[AGXW_G17_WAIT_SLOTS];    /* microseconds */
    uint32_t last_polls[AGXW_G17_WAIT_SLOTS]; /* condition tests */
    uint32_t max_polls[AGXW_G17_WAIT_SLOTS];
    uint32_t last_end[AGXW_G17_WAIT_SLOTS];   /* enum agxw_g17_wait_end */
};
_Static_assert(sizeof(struct agxw_g17_waits_record) == 208u, "AgxwWaits layout");

#define AGXW_G17_TRACE_MAGIC UINT32_C(0x42373147) /* 'G17B' */
/* Version 2 appends `waits` (struct agxw_g17_wait_record); version 3 appends
 * `kmd_waits` (struct agxw_kmd_wait_record, the KMD's stop/teardown drains,
 * filled by the driver at unified stop). Every earlier field keeps its offset.
 * Decoder: integration/agx-wddm-g17-boot/decode-trace-v3.c (reads v1-v3). */
#define AGXW_G17_TRACE_VERSION 3u
#define AGXW_G17_TRACE_V1_SIZE 784u
#define AGXW_G17_TRACE_V2_SIZE 1024u
#define AGXW_G17_TRACE_APP_MESSAGES 8u

struct agxw_g17_role_trace {
    uint64_t hello;
    uint32_t version;
    uint32_t endpoint_bitmap[8];
    uint32_t epmap_messages;
    uint32_t started_system_endpoints; /* bitmap of EPs 0..31 */
    uint32_t iop_power;
    uint32_t ap_power;
    uint64_t crashlog_request;
    uint32_t crashlog_matches_view; /* request VA == (DATA + 0xa0000) & 2^40-1 */
    uint32_t crashed;
    uint32_t initdata_acked;
    uint32_t ack_polls;
    uint32_t received;
    uint32_t sent;
    uint32_t dma_requests;
    uint64_t last_dma_request;
    uint64_t last_dma_physical;
    uint32_t refused_requests;
    uint32_t unexpected;
    uint64_t last_unexpected;
    uint32_t last_unexpected_endpoint;
    uint32_t syslog_logs;
    uint32_t oslog_logs;
    uint32_t app_count;
    uint64_t app[AGXW_G17_TRACE_APP_MESSAGES];
    uint8_t app_endpoint[AGXW_G17_TRACE_APP_MESSAGES];
};

struct agxw_g17_boot_trace {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t stage;        /* last stage entered */
    uint32_t failed_stage; /* 0 when no failure */
    int32_t status;        /* first failure */
    uint64_t detail;       /* first failure detail (register value etc.) */
    uint32_t cpu_started_mask;
    uint32_t cpu_stop_requested_mask;
    uint32_t retained;
    uint32_t power_before[2]; /* gpx, gfx pwrstate */
    uint32_t power_after[2];
    uint32_t id_version;
    uint32_t id_counts_1;
    uint32_t core_masks[3];
    uint32_t total_cores;
    uint32_t boot_control_before;
    uint32_t boot_control_after;
    uint32_t gating_before;
    uint32_t gating_after;
    uint64_t root_before_start[3];
    uint64_t root_adopted[3];
    uint64_t secondary_before_mirror[3];
    uint32_t secondary_mirrored;
    uint64_t lower_root;
    uint64_t upper_root;
    uint64_t crash_view_va[2];
    uint64_t timestamp;
    uint64_t initdata_root[2];
    uint32_t counters_before_openings[6];
    uint32_t counters_after_openings[6];
    uint32_t counters_after_idle[6];
    uint32_t reports_drained;
    uint32_t trace_records;
    uint32_t recovery_events;
    uint32_t graph_state;
    int32_t graph_error;
    int32_t uat_status;
    struct agxw_g17_role_trace role[AGXW_G17_ROLES];
    /* version 2 */
    struct agxw_g17_wait_record waits;
    /* version 3 */
    struct agxw_kmd_wait_record kmd_waits;
};
_Static_assert(offsetof(struct agxw_g17_boot_trace, waits) == AGXW_G17_TRACE_V1_SIZE,
               "trace v1 layout");
_Static_assert(offsetof(struct agxw_g17_boot_trace, kmd_waits) == AGXW_G17_TRACE_V2_SIZE,
               "trace v2 layout");
_Static_assert(sizeof(struct agxw_g17_boot_trace) ==
                   AGXW_G17_TRACE_V2_SIZE + sizeof(struct agxw_kmd_wait_record),
               "trace v3 size");

struct agxw_g17_buffer_state {
    uint64_t request; /* first accepted request payload */
    uint64_t physical;
    uint64_t size;
    uint8_t set;
};

#define AGXW_G17_RX_RING 64u
/* Messages drained from the hardware FIFO but not yet handled (for example
 * while a send waits for a full outbound FIFO). */
struct agxw_g17_rx_ring {
    uint64_t payload[AGXW_G17_RX_RING];
    uint8_t endpoint[AGXW_G17_RX_RING];
    uint32_t head;
    uint32_t count;
};

struct agxw_g17_role {
    struct agxw_g17_rx_ring rx;
    uint32_t window;
    uint8_t cpu_started;
    uint8_t hello_done;
    uint8_t epmap_done;
    uint8_t iop_ack;
    uint8_t ap_ack;
    uint8_t crashlog_set;
    uint8_t crashed;
    uint8_t acked;
    uint8_t failed;
    int32_t failure;
    uint32_t endpoints[8];
    struct agxw_g17_buffer_state syslog, ioreport, oslog;
};

/* Copies of drained report records (diagnosis only; never read back by the
 * protocol). Channel 0 keeps the first records, channel 1 a ring of the
 * last ones; the counts keep counting past capacity. */
#define AGXW_G17_REPORT_LOG_MAGIC UINT32_C(0x4c373147) /* 'G17L' */
#define AGXW_G17_REPORT_LOG_VERSION 2u
#define AGXW_G17_REPORT_LOG_CHANNEL0 24u
#define AGXW_G17_REPORT_LOG_CHANNEL1 256u
#define AGXW_G17_REPORT_BYTES 0x48u
#define AGXW_G17_REPORT_NONE UINT32_C(0xffffffff)

struct agxw_g17_report_entry {
    uint32_t role;
    uint32_t channel;
    uint32_t ordinal; /* per role and channel */
    uint32_t slot;    /* ring index the firmware wrote */
    uint64_t counter; /* cntvct when drained */
    uint8_t raw[AGXW_G17_REPORT_BYTES];
};

struct agxw_g17_report_log {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t channel0_seen;
    uint32_t channel1_seen;
    uint32_t first_recovery; /* index into channel0, or AGXW_G17_REPORT_NONE */
    uint32_t ordinals[2][2]; /* [role][channel] */
    uint32_t channel1_kept;  /* records in the ring (periodic ones are only counted) */
    uint32_t periodic;       /* 0x105, 0x106, 0x3000247 records counted, not kept (T2) */
    struct agxw_g17_report_entry channel0[AGXW_G17_REPORT_LOG_CHANNEL0];
    struct agxw_g17_report_entry channel1[AGXW_G17_REPORT_LOG_CHANNEL1];
};

/* The firmware's record of a halt. */
struct agxw_g17_recovery_halt {
    uint32_t reason;       /* 0: a queue made no progress in time */
    uint32_t slots_walked;
    uint32_t slot_word;
    uint32_t reserved;
    uint64_t detail;
    uint64_t slot_mask;
};

/* What the firmware's in-place GPU recovery did (agxw_g17_boot_recover). */
struct agxw_g17_recovery {
    uint32_t pending;     /* a halt was reported and not answered yet */
    uint32_t answering;   /* agxw_g17_boot_recover is at it */
    uint32_t report_owed; /* the last halt was answered before its report came */
    uint32_t halts;       /* halts answered */
    uint32_t completed;
    uint32_t failed;
    int32_t last_error;
    uint32_t reserved;
    /* Halts can follow from the one before: the first one names the cause. */
    struct agxw_g17_recovery_halt first, last;
    uint64_t generation;
    uint32_t phase_first; /* the phase word the last recovery found */
    uint32_t phase_last;  /* and the last one it read */
    uint32_t halt_us;
    uint32_t reset_us;
};

/* One halt the host answered, or one wait it gave up on without a halt. The boot
 * fills what the firmware and the registers say, the job what it had in flight,
 * the platform whose address space it was (diagnosis only). */
#define AGXW_G17_RECOVERY_LOG_MAGIC UINT32_C(0x48373147) /* 'G17H' */
#define AGXW_G17_RECOVERY_LOG_VERSION 1u
#define AGXW_G17_RECOVERY_LOG_FIRST 4u /* kept; the events after them rotate */
#define AGXW_G17_RECOVERY_LOG_EVENTS 12u
#define AGXW_G17_RECOVERY_UNKNOWN UINT32_C(0xffffffff)
#define AGXW_G17_RECOVERY_EVENT_HALT 0u
#define AGXW_G17_RECOVERY_EVENT_NO_HALT 1u

struct agxw_g17_recovery_event {
    uint64_t counter;       /* when the host took it */
    uint64_t generation;    /* the firmware's count of resets */
    uint64_t fault_info;    /* SGX +0xd8c0: 0 is no fault, or the GPU was off */
    uint64_t fault_address; /* SGX +0xd8c8, in units of 64 bytes */
    struct agxw_g17_recovery_halt halt;
    uint32_t ordinal;       /* from 1 */
    uint32_t kind;          /* AGXW_G17_RECOVERY_EVENT_* */
    uint32_t blamed;        /* the queue its report names, or UNKNOWN */
    int32_t status;         /* of the handshake */
    uint32_t halt_us, reset_us;
    uint32_t pstate;        /* the GPU's always-on performance state word */
    uint32_t draws, computes; /* in flight */
    uint32_t newest[2];     /* newest generation published: draw, compute */
    uint32_t pid;           /* of the address space's owner */
    uint64_t list[2][2];    /* the schedulers' job lists: head and tail */
    uint64_t root;          /* of the address space the queues ran in */
    uint64_t walk[3];       /* its entries for the address, top down; ~0: no such table */
};
_Static_assert(sizeof(struct agxw_g17_recovery_event) == 176, "AgxwG17RecoveryLog layout");

struct agxw_g17_recovery_log {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t count;     /* events seen */
    uint32_t reported;  /* the queue the last report named */
    uint32_t reserved;
    struct agxw_g17_recovery_event events[AGXW_G17_RECOVERY_LOG_EVENTS];
};

struct agxw_g17_boot {
    struct agxw_g17_boot_ops ops;
    struct agxw_g17_boot_config config;
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_g17_graph graph;
    struct ntasi_agx_uat_path_snapshot journal[AGXW_G17_MAX_OBJECT_PAGES];
    struct agxw_g17_role roles[AGXW_G17_ROLES];
    struct agxw_g17_boot_trace trace;
    uint64_t snapshot[3];
    /* Graphics/compute stamp flags (resources.rs drain_reports): role 0,
     * report channel 0, type-1 records OR qword@4 into [0] and qword@12
     * into [1]. Render completion needs 0xc00, compute bit 12. */
    uint64_t signalled[2];
    struct agxw_g17_report_log report_log;
    uint32_t perf_policy_applied; /* the policy in force (P3) */
    /* Job item 84: TTBAT slots owned by a job session (never released: jobs
     * are retained until reboot). */
    uint64_t job_contexts;
    /* GFX1 power-controller decisions seen in drained trace records. */
    struct {
        uint32_t updates;    /* 0x3000209 */
        uint32_t last_state; /* its state argument (record + 20) */
        uint32_t events_21d; /* 0x300021d */
        uint32_t reserved;
    } perf;
    uint8_t attempted;
    uint8_t running;
    uint8_t faulted;
    uint8_t retained_stop; /* 0=live, 1=requested, 2=ASC readback complete */
    /* The GPU off (agxw_g17_boot_gpu_off): GFX and GPX confirmed OFF. From
     * then on no register, mailbox or TLB access reaches the hardware; each
     * one refused is counted. The last stop readback, per role. */
    uint8_t powered_off;
    /* Set when the GPU was cleanly halted and powered off for S4/Fast Startup
     * suspend (not a permanent fail-stop). agxw_g17_boot_power_lost() treats
     * this as AGXW_G17_POWER_LOST_DOMAIN so D0 resume cold-restarts the GPU. */
    uint8_t suspended_off;
    uint32_t refused_after_off;
    uint32_t stop_last[AGXW_G17_ROLES][2]; /* CPU_CONTROL, CPU_STATUS */
    /* Set by the admit (COUNTER-RATE-FAILURES.md); 0 before it, and every wait
     * then expires at once (fail closed). */
    uint32_t ticks_per_us;
    struct agxw_g17_clock_record clock;
    struct agxw_g17_waits_record waits; /* AgxwWaits */
    uint32_t wait_polls;                /* the current wait's failed condition tests */
    uint32_t current_effort;            /* last RegionC + 0xe4 host effort (0..0x10000) */
    uint32_t default_max_power_mw;      /* RegionC default max power cap (mW) */
    uint32_t default_pstate_cap_a;      /* RegionC default P-state cap A (x100) */
    uint32_t default_pstate_cap_c;      /* RegionC default P-state cap C (x100) */
    uint32_t current_max_power_mw;      /* active thermal power cap (mW) */
    uint32_t current_pstate_cap;        /* active thermal P-state cap (x100) */
    uint32_t special_ch0_logged;        /* rotating slot index for non-stamp ch0 events */
    uint32_t tvb_grow_replies;          /* DeviceControlOp::TvbGrowReply (0x08) sent */
    /* Opaque G15C 26B123 boot/initdata runtime state (allocated by
     * agxw_g15_boot_run when config.is_g15c != 0; NULL on J813 G17). */
    void *g15;
    /* The KMD's J715 agx16 session (config.g16 != NULL), owned by the KMD. */
    void *g16;
    /* Opaque J313 T8103 G13G 26B131 (g14_v27_2) boot/runtime state (allocated
     * by agxw_g14_v27_2_boot_run when config.is_g14_v27_2 != 0). */
    void *g14;
    /* Opaque T8152 G18G boot/runtime state (allocated by agxw_g18_boot_run
     * when config.is_g18g != 0). */
    void *g18;
    /* Opaque T6040/T6041 M4 Pro/Max single-ASC merged-root HAL200 DUAL state
     * (allocated by agxw_g16x_boot_run when config.is_g16x != 0). */
    void *g16x;
    /* Firmware profile chosen by the admit from the DATA sizes:
     * AGXW_G17_PROFILE_25G76 or AGXW_G17_PROFILE_26B123. */
    uint32_t profile;
    struct agxw_g17_recovery recovery;
    struct agxw_g17_recovery_log recovery_log;
};

/* GPU registers read after a failure, once both CPUs are stopped (items
 * 48-50; the list is Linux read-m5-stopped-ksm.py's, verified on M5). */
#define AGXW_G17_STOPPED_MAGIC UINT32_C(0x53373147) /* 'G17S' */
#define AGXW_G17_STOPPED_VERSION 1u
#define AGXW_G17_STOPPED_NOT_FAULTED 0x1u   /* no stop was requested: nothing read */
#define AGXW_G17_STOPPED_NOT_QUIESCED 0x2u  /* a CPU still runs: no GPU register read */
#define AGXW_G17_STOPPED_POWER_OFF 0x4u     /* GPU power not fully on: stopped there */
#define AGXW_G17_STOPPED_QUEUE_SKIPPED 0x8u /* queue 11 not selected: queue registers skipped */
#define AGXW_G17_STOPPED_LIVE 0x10u          /* read live at a failure, before the stop (62-63) */
#define AGXW_G17_STOPPED_NOT_RUNNING 0x20u   /* live read refused: no running session */
enum agxw_g17_stopped_slot {
    AGXW_G17_STOPPED_FAULT_MASK0 = 0, /* +0xc0b0 */
    AGXW_G17_STOPPED_FAULT_MASK1,     /* +0xc0c8 */
    AGXW_G17_STOPPED_FAULT_MASK2,     /* +0xc0d8 */
    AGXW_G17_STOPPED_ACTIVE_STATE,    /* +0xc128 */
    AGXW_G17_STOPPED_DM0_MASK,        /* +0xc160 */
    AGXW_G17_STOPPED_DM1_MASK,        /* +0xc168 */
    AGXW_G17_STOPPED_DM2_MASK,        /* +0xc170 */
    AGXW_G17_STOPPED_COMMAND,         /* +0xc0f0 */
    AGXW_G17_STOPPED_QUEUE,           /* +0xc0f8 */
    AGXW_G17_STOPPED_SLOT_STATE,      /* +0xc020 */
    AGXW_G17_STOPPED_SLOT_TIME,       /* +0xc028 */
    AGXW_G17_STOPPED_SLOT_PROGRESS,   /* +0xc078 */
    AGXW_G17_STOPPED_SLOT_REGS
};
struct agxw_g17_stopped_regs {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t flags;
    uint32_t cpu_control[2]; /* ASC +0x44 */
    uint32_t cpu_status[2];  /* ASC +0x48 */
    uint32_t power[2];       /* SGX +0xe80000, +0xe80110 */
    uint32_t selected_slot;  /* SGX +0x10398 */
    uint32_t reserved;
    uint64_t event_producer[4]; /* SGX +0x21168 + 8n */
    uint64_t slot[AGXW_G17_STOPPED_SLOT_REGS];
    uint64_t selected_queue;  /* SGX +0x103a8 */
    uint64_t queue_enable;    /* SGX +0x21008 (queue 11 selected only) */
    uint64_t queue_stamp;     /* SGX +0x21020 */
    uint64_t queue_completed; /* SGX +0x21028 */
    uint64_t gmmu_bank;       /* SGX +0xd800 */
    uint64_t gmmu_fault_info; /* SGX +0xd8c0, selected bank */
    uint64_t gmmu_fault_addr; /* SGX +0xd8c8, G14X+/G17 faulting GPU VA */
};

/* Read-only; valid only after agxw_g17_boot_fault() (or a failed startup)
 * asked both CPUs to stop. Never writes a register. */
void agxw_g17_boot_read_stopped(struct agxw_g17_boot *boot, struct agxw_g17_stopped_regs *out);
/* The same list, read live while both CPUs still run (items 62-63): only for
 * a failure past publication, before agxw_g17_boot_fault(). Never writes. */
void agxw_g17_boot_read_live(struct agxw_g17_boot *boot, struct agxw_g17_stopped_regs *out);

/* `boot` must be zero-initialized by the caller before the first call.
 * Run the complete startup once. Returns 0 when both roles run and the idle
 * policy retired. On failure after the first CPU start, both CPUs have been
 * asked to stop and boot->trace.retained == 1: the caller must keep `boot`,
 * every graph/table/DMA allocation and every mapping until reboot. */
int agxw_g17_boot_run(struct agxw_g17_boot *boot, const struct agxw_g17_boot_ops *ops,
                      const struct agxw_g17_boot_config *config);

/* After a wake that may have cut the GPU's power (hibernation): whether this
 * running session is gone, read from what a cold boot leaves behind. The
 * caller holds every runtime user out. Never writes; reads no register of an
 * unpowered block. Answers AGXW_G17_POWER_KEPT for a session that is not
 * running, and for the firmware families with a boot of their own. */
#define AGXW_G17_POWER_KEPT 0u
#define AGXW_G17_POWER_LOST_HANDOFF 1u /* the handoff page is not this session's */
#define AGXW_G17_POWER_LOST_ROOT 2u    /* nor is the kernel's TTBAT slot */
#define AGXW_G17_POWER_LOST_DOMAIN 3u  /* GFX is not powered */
#define AGXW_G17_POWER_LOST_CPU 4u     /* GFX is powered, a coprocessor was never started */
uint32_t agxw_g17_boot_power_lost(struct agxw_g17_boot *boot);
/* The complete startup again, only after agxw_g17_boot_power_lost() says so
 * (refused otherwise). Everything the old session owned is forgotten: no
 * firmware holds it, so its memory may be used again for the new one. The
 * contract is agxw_g17_boot_run's. */
int agxw_g17_boot_run_cold(struct agxw_g17_boot *boot, const struct agxw_g17_boot_ops *ops,
                           const struct agxw_g17_boot_config *config);

/* Caller has closed producers, proved all queue owners retired, and drained
 * service callbacks. Stops both ASCs with bounded readback; retains every
 * firmware-visible mapping. This is not permission to free DMA memory. */
int agxw_g17_boot_stop_retained(struct agxw_g17_boot *boot);

/* The GPU off, the forced path for a class A user past its bound (the
 * coordinator's decision): steps 2 and 3, the caller having done step 1 (no
 * new GPU work, no new mailbox traffic) and holding every runtime user out.
 * 2. The firmware stopped on both roles, confirmed by the retained stop's
 *    readback (a session a fault already stopped is read back, not stopped
 *    again). 3. GFX, then GPX, driven to OFF, each confirmed by PS_ACTUAL,
 *    bounded. 0 when the GPU is off; from then on no access reaches the
 *    hardware (powered_off). Otherwise the step not confirmed and the last
 *    values read are in `out`, and nothing after that step was touched. */
#define AGXW_G17_GPU_OFF_STEP_FW_STOP 2u
#define AGXW_G17_GPU_OFF_STEP_POWER 3u
struct agxw_g17_gpu_off_result {
    uint32_t step;                     /* 0 off; 2 the firmware stop, 3 a power state, not confirmed */
    uint32_t domain;                   /* step 3: the PS register not confirmed OFF (GFX 0xe80110, GPX 0xe80000) */
    uint32_t control[AGXW_G17_ROLES];  /* the last stop readback: CPU_CONTROL, */
    uint32_t status[AGXW_G17_ROLES];   /* and CPU_STATUS, per role */
    uint32_t power_gfx, power_gpx;     /* the last PS words read (0 when not read) */
};
int agxw_g17_boot_gpu_off(struct agxw_g17_boot *boot, struct agxw_g17_gpu_off_result *out);

/* ---- Services for the job runtime (valid only while `running`). ---- */

/* Send `payload` on the control endpoint (0x21) of `role`. */
int agxw_g17_boot_send_control(struct agxw_g17_boot *boot, uint32_t role, uint64_t payload);
/* M5 Pro/Max/Ultra (M5_GRAPH, T6050) SGX KSM host-port (0x4090/0x4098)
 * queue configuration and kick-advance helpers (Linux g17/fw/m5/queue.rs
 * HardwareSubmission + regs.rs submit_m5_work_with_gating). No-op on
 * common26 / J813 / J700 boards. */
int agxw_g17_boot_m5_host_port_render(struct agxw_g17_boot *boot, uint8_t frag_qid,
                                      uint64_t frag_va, uint8_t ta_qid, uint64_t ta_va,
                                      uint8_t priority, int configured);
int agxw_g17_boot_m5_host_port_compute(struct agxw_g17_boot *boot, uint8_t qid, uint64_t va,
                                       uint8_t priority, int configure);
int agxw_g17_boot_m5_host_port_advance(struct agxw_g17_boot *boot, uint8_t qid);
/* One bounded polling step: service both mailboxes, drain report rings
 * (accumulating `signalled`), fail on a recovery report or crash. */
int agxw_g17_boot_poll(struct agxw_g17_boot *boot);
/* The firmware halts the GPU itself when a queue makes no progress. On the
 * profiles where that can be answered agxw_g17_boot_poll returns
 * AGXW_G17_BOOT_ERR_REPORT, without failing the boot, until
 * agxw_g17_boot_recover (PASSIVE_LEVEL, about a second at most) answered it:
 *   0         the GPU is reset, every queue goes on after its recovery target
 *   ERR_BUSY  nothing is halted (or this profile has no recovery): untouched
 *   other     the handshake did not finish: the caller faults the boot
 * `on_halted` runs while the GPU stands still; it publishes the targets. */
int agxw_g17_boot_recoverable(const struct agxw_g17_boot *boot);
int agxw_g17_boot_recovery_pending(const struct agxw_g17_boot *boot);
int agxw_g17_boot_recover(struct agxw_g17_boot *boot, void (*on_halted)(void *ctx), void *ctx);
/* The log's newest event, NULL before the first; and one more for a wait that
 * ended without a halt. A new event overwrites the oldest rotating one. */
struct agxw_g17_recovery_event *agxw_g17_boot_recovery_event(struct agxw_g17_boot *boot);
void agxw_g17_boot_recovery_no_halt(struct agxw_g17_boot *boot);
/* Non-zero if any GFX/GFX1 report or trace ring still has consumer != producer
 * (e.g., after drain_reports hit REPORT_LIMIT = 128). */
int agxw_g17_boot_reports_pending(struct agxw_g17_boot *boot);
/* Non-zero if GFX (role 0) or GFX1 channel 0 has pending reports, or GFX1
 * channel 1 (periodic 0x3000247 ticks) is backed up >= 256 entries. */
int agxw_g17_boot_reports_need_wake(struct agxw_g17_boot *boot);
void agxw_g17_boot_sleep(struct agxw_g17_boot *boot, uint32_t us);
/* Publish TTBAT[ctx] = (ttb0, ttb1), each already tagged `| 1 | ctx << 48`,
 * under the handoff lock; refuses a non-empty slot; then invalidates. */
int agxw_g17_boot_publish_context(struct agxw_g17_boot *boot, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1);
/* WDDM device VMs (checkpoint 2): set TTBAT[ctx] = (ttb0, ttb1) whatever the
 * slot holds, under the handoff lock, then invalidate. ttb0 == ttb1 == 0
 * clears the slot; a slot owned by a job session (job_contexts) is never
 * cleared (ERR_BUSY: the session is retained until reboot). Non-zero values
 * must be tagged `| 1 | ctx << 48` like publish_context; ctx is 5..62. */
int agxw_g17_boot_replace_context(struct agxw_g17_boot *boot, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1);
/* DestroyDevice (security fix 3): like replace_context, and also when the
 * session is no longer usable (faulted, or a failed startup asked both CPUs to
 * stop): then the slot is written without the handoff lock, since no firmware
 * CPU may take it, and invalidated. Clearing a job-owned slot is still
 * refused; redirect it to a driver-owned root instead. ERR_STATE when the
 * session never had its UAT regions. */
int agxw_g17_boot_redirect_context(struct agxw_g17_boot *boot, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1);
/* Read TTBAT[ctx] (diagnostics; no lock, no write). Returns 0 or ERR_ARGUMENT. */
int agxw_g17_boot_read_context(const struct agxw_g17_boot *boot, uint32_t ctx, uint64_t out[2]);
/* Invalidate GPU translations (dsb sy; tlbi; dsb sy) after a mapping change. */
void agxw_g17_boot_invalidate(struct agxw_g17_boot *boot);
/* Invalidate GPU translations for one UAT ASID / TTBAT slot (ASIDE1OS, or
 * VMALLE1OS when ops.tlbi_asid is NULL). */
void agxw_g17_boot_invalidate_asid(struct agxw_g17_boot *boot, uint32_t asid);

/* ---- WDDM device-VM driver objects (security fix 1c/1d) ---- */
/* One driver object a job mapped into a WDDM device VM: `pages` 16 KiB pages
 * at `va`, physically contiguous from `physical`, all with one protection. */
struct agxw_g17_vm_object {
    uint64_t va;
    uint64_t physical;
    uint32_t pages;
    uint32_t reserved;
};
struct agxw_g17_vm_check {
    uint32_t objects;
    uint32_t pages_checked;
    uint32_t mismatched;  /* pages still wrong after any re-assert */
    uint32_t reasserted;  /* objects re-asserted */
    int32_t reassert_status; /* first non-OK agxw_kernel_uat result, else 0 */
    uint32_t reserved;
    uint64_t first_bad_va;
};
#define AGXW_G17_VM_CHECK_REASSERT_ON_MISMATCH 0x1u /* once per object */
#define AGXW_G17_VM_CHECK_REASSERT_ALWAYS 0x2u      /* after a VidMm PDE change */
/* Every page of every object must translate through `mapper` to its own
 * backing with exactly the 42/42 leaf ntasi_agx_uat_pte_encode gives for
 * `prot` (physical address and permission). Re-assertion goes through
 * agxw_kernel_uat_reconcile_pages (the mapping must be one map_pages made).
 * `pages`/`journal` are caller scratch of `scratch` entries (>= the largest
 * object). Returns 0 when every page is intact, 1 when one is still wrong,
 * or AGXW_KERNEL_UAT_ERR_ARGUMENT. */
int agxw_g17_vm_objects_check(struct agxw_kernel_uat_mapper *mapper,
                              const struct agxw_g17_vm_object *objects, uint32_t count,
                              const struct ntasi_agx_uat_prot *prot, uint64_t *pages,
                              struct ntasi_agx_uat_path_snapshot *journal, uint32_t scratch,
                              uint32_t flags, struct agxw_g17_vm_check *out);

/* ---- WDDM DDI journal (checkpoint 2, persisted as AgxwDdiJournal) ---- */
/* A fixed-size ring of the last DDI refusals, failures and milestones of the
 * G17 render adapter, plus the scheduler-callback probe (whether
 * DxgkCbSynchronizeExecution and DxgkCbQueueDpc work without an interrupt
 * resource). Little-endian, no pointers: decoded by
 * integration/agx-wddm-g17-render-start/decode-ddi-journal.py. */
#define AGXW_G17_DDI_JOURNAL_MAGIC UINT32_C(0x44373147) /* 'G17D' */
#define AGXW_G17_DDI_JOURNAL_VERSION 1u
#define AGXW_G17_DDI_JOURNAL_ENTRIES 64u
#define AGXW_G17_DDI_STATUS_NONE INT32_C(0x7fffffff)
enum agxw_g17_ddi {
    AGXW_G17_DDI_START = 1,
    AGXW_G17_DDI_QUERY_SEGMENT = 2,
    AGXW_G17_DDI_CREATE_DEVICE = 3,
    AGXW_G17_DDI_DESTROY_DEVICE = 4,
    AGXW_G17_DDI_CREATE_CONTEXT = 5,
    AGXW_G17_DDI_DESTROY_CONTEXT = 6,
    AGXW_G17_DDI_CREATE_ALLOCATION = 7,
    AGXW_G17_DDI_BUILD_PAGING = 8,
    AGXW_G17_DDI_SET_ROOT = 9,
    AGXW_G17_DDI_SUBMIT = 10,
    AGXW_G17_DDI_JOB_OPEN = 11,
    AGXW_G17_DDI_JOB_SUBMIT = 12,
    AGXW_G17_DDI_SERVICE = 13,
    AGXW_G17_DDI_NOTIFY = 14,
    AGXW_G17_DDI_RESET = 15,
    AGXW_G17_DDI_RESTART = 16,
    AGXW_G17_DDI_CREATE_PROCESS = 17,
    AGXW_G17_DDI_QUERY_ADAPTER_INFO = 18, /* detail = DXGK_QUERYADAPTERINFOTYPE */
    /* FAILURE-MODES-user-present-path.md C1: a DxgkDdiPresent call of a
     * non-GDI context (the first 16). status = what Present returned; where =
     * DXGK_PRESENTFLAGS [13:0] | flip reject reason [23:16] | source plan
     * shareable [24], primary [25], direct_scanout [26], cpu_visible [27],
     * plan read [28], lift on [29], and (FAILURE-MODES-user-present-path-2.md
     * L3, a record only) a standard-primary plan [30], source size at least the
     * scanout's stride * height [31]; detail = source size in 4 KiB pages << 32 |
     * DmaSize [31:16] | DmaBufferPrivateDataSize [15:0] (each saturating). */
    AGXW_G17_DDI_PRESENT = 19
};
/* START / OK detail: root index bits [15:0], idle service ms [31:16], split
 * delay us [62:32], and (0.19.18.0) refused command bytes persisted
 * (AgxwPersistRefusedPayload) [63]. */
#define AGXW_G17_DDI_START_REFUSED_PAYLOAD (UINT64_C(1) << 63)
enum agxw_g17_ddi_reason {
    AGXW_G17_REASON_OK = 0,            /* milestone */
    AGXW_G17_REASON_NOT_READY = 1,
    AGXW_G17_REASON_ARGUMENT = 2,
    AGXW_G17_REASON_CONTEXT_RANGE = 3, /* no free TTBAT slot 5..62 */
    AGXW_G17_REASON_ALLOCATION = 4,
    AGXW_G17_REASON_PUBLISH_FAILED = 5,
    AGXW_G17_REASON_VM_NOT_PUBLISHED = 6,
    AGXW_G17_REASON_DMA_FETCH = 7,
    AGXW_G17_REASON_CMD_HEADER = 8,
    AGXW_G17_REASON_CMD_TYPE = 9,     /* attachments / other types refused (compute until 0.19.20.0) */
    AGXW_G17_REASON_SHADOW_PRESENT = 10,
    AGXW_G17_REASON_JOB_OPEN_FAILED = 11,
    AGXW_G17_REASON_JOB_SUBMIT_REFUSED = 12,
    AGXW_G17_REASON_JOB_FAULTED = 13,
    AGXW_G17_REASON_NOTIFY_FAILED = 14,
    AGXW_G17_REASON_LOST = 15,
    AGXW_G17_REASON_SECOND_CONTEXT = 16,
    AGXW_G17_REASON_PRIVATE_MAPPING_LOST = 17,
    AGXW_G17_REASON_ROOT_STALE = 18,
    AGXW_G17_REASON_PLAN_REFUSED = 19,
    AGXW_G17_REASON_SHADOW_LEASE = 20,
    AGXW_G17_REASON_RETAINED = 21,    /* slot kept for a retained job session */
    AGXW_G17_REASON_QUEUE_FULL = 22,
    AGXW_G17_REASON_PRIVATE_DATA = 23,
    AGXW_G17_REASON_CONTEXT = 24,
    AGXW_G17_REASON_TIMEOUT = 25,
    /* security fixes (FAILURE-MODEL.md F1-F4) */
    AGXW_G17_REASON_DRIVER_RANGE_SKIP = 26, /* a VidMm leaf write into the driver range */
    AGXW_G17_REASON_REASSERTED = 27,        /* driver mappings re-asserted */
    AGXW_G17_REASON_RESERVATION = 28,       /* per-process VA reservation result */
    AGXW_G17_REASON_REDIRECTED = 29,        /* a destroyed VM's slot now names its empty root */
    AGXW_G17_REASON_DESTROY_BUSY = 30,      /* DestroyDevice found work that did not go idle */
    AGXW_G17_REASON_PARTIAL_LEAF = 31,      /* 4 KiB leaf update not whole 16 KiB groups: invalidated */
    /* Job memory pool (FAILURE-MODEL.md A7). JOB_OPEN: this open's pool use
     * (agxw_g17_ddi_pool_detail), status = the prewarm's. START: one prewarm
     * pass ended (agxw_g17_ddi_prewarm_detail), status = its NTSTATUS. */
    AGXW_G17_REASON_JOB_POOL = 32,
    /* FAILURE-MODEL.md A8: a fence report or submit that would break the
     * node's fence order was refused and nothing was sent to dxgkrnl.
     * status = enum agxw_g17_fence_refusal, detail = reference << 32 | fence. */
    AGXW_G17_REASON_FENCE_REFUSED = 33,
    /* FAILURE-MODEL.md A9: SERVICE, the oldest outstanding G17 fence is still
     * not reported AGXW_G17_STALL_FIRST_MS / _SECOND_MS after it became the
     * oldest. status = agxw_g17_ddi_stall_status, detail =
     * agxw_g17_ddi_stall_detail, where = slot | ctx << 8 | fence[15:0] << 16. */
    AGXW_G17_REASON_STALL = 34,
    /* FAILURE-MODEL.md A11: a retained job moves to the next device.
     * CREATE_DEVICE: taken over with its slot, detail = record << 32 |
     * generation. JOB_OPEN: the rebind at its first submit, status = job
     * result; detail = objects << 48 | hand-offs << 32 | elapsed_us, or
     * job->handoff_detail when refused. */
    AGXW_G17_REASON_HANDOFF = 35,
    /* FAILURE-MODEL.md A12 (job item 91): a retained job's driver objects
     * scrubbed before another device can map them. DESTROY_DEVICE (when the
     * job is retained) or CREATE_DEVICE (if that one was refused); status =
     * job result; detail = scrubbed 16 KiB pages << 32 | elapsed_us, or
     * job->scrub_detail when refused. */
    AGXW_G17_REASON_SCRUB = 36,
    /* FAILURE-MODEL.md A12: which device holds the boot's job. JOB_OPEN when
     * a device opens it or takes it over, DESTROY_DEVICE when it goes;
     * detail = ordinal << 48 (1 = the device that opened it, + 1 per
     * hand-off) | mode << 40 (AGXW_G17_BINDING_*) | generations this device
     * retired << 20 | the job's last retired generation (20 bits each). */
    AGXW_G17_REASON_BINDING = 37,
    /* FAILURE-MODES-singlepage.md (0.19.17.0). BUILD_PAGING: a level-0
     * DriverProtection SINGLE_PAGE update was applied (one read-only AGX PTE
     * in every touched entry, or all invalid). where =
     * agxw_g17_ddi_single_page_where, status = AllocationSizeInBytes
     * (saturating u32), detail = agxw_g17_ddi_single_page_detail. */
    AGXW_G17_REASON_SINGLE_PAGE = 38,
    /* BUILD_PAGING: a client-process level-0 update the KMD would not apply
     * was dropped: invalid entries written, process marked, SUCCESS returned.
     * where = agxw_g17_ddi_drop_where, status = the internal refusal status,
     * detail = agxw_g17_ddi_drop_detail. */
    AGXW_G17_REASON_PAGING_DROPPED = 39,
    /* SUBMIT: refused because the context's process has dropped binds.
     * where = vm | ctx << 8 | context id << 16, status = the process's
     * dropped-update count, detail = agxw_g17_ddi_binds_dropped_detail (its
     * first drop). */
    AGXW_G17_REASON_BINDS_DROPPED = 40,
    /* FAILURE-MODES-refusal-evidence.md (0.19.18.0). JOB_SUBMIT after a
     * JOB_SUBMIT_REFUSED, or JOB_OPEN after a JOB_OPEN_FAILED, whose cause is
     * the command check (agxw_g17_refusal_account). status = the translator's
     * status (0: it accepted). where: step [3:0], first mismatching parameter
     * [6:4] (1 width .. 5 tib_blocks; from 0.19.19.0, 5 is tib_blocks above
     * 4), mismatch mask [11:7], USC check [12],
     * detail is the refused covers() range [13], persisted record [14],
     * truncated [15], payload field offset [27:16] (0xfff none), boot count
     * [31:28] (saturating). detail: mismatch: retained [31:0] | command
     * [63:32] (saturating); range: address [47:0] | size [61:48]
     * (saturating) | access [63:62]; else the field's value. The first 8 per
     * boot, then powers of two of the count. */
    AGXW_G17_REASON_REFUSAL = 41,
    /* FAILURE-MODES-g17-compute.md N (0.19.20.0). SUBMIT: a COMPUTE on a VM
     * with no render job yet (Linux needs a retired render, live_boot.rs:449):
     * status STATUS_NOT_SUPPORTED, where = vm | ctx << 8 | context id << 16,
     * detail = fence. A REFUSAL line follows (step 15). */
    AGXW_G17_REASON_COMPUTE_NO_RENDER = 42,
    /* SUBMIT (the check at SubmitCommandVirtual) or JOB_SUBMIT (publication):
     * a COMPUTE the job refused. status = the job result (-13 ENOTSUPP class,
     * -6 EINVAL class, -8 busy), detail = the job's last retired render
     * generation << 32 | fence. A REFUSAL line follows when the check named
     * it (steps 8-14). */
    AGXW_G17_REASON_COMPUTE_REFUSED = 43,
    /* F107, JOB_SUBMIT: a published render generation whose tib_blocks
     * differs from the job's previous generation (generation 1 always).
     * status 0, detail = generation << 32 | previous tib << 16 (0xffff: none)
     * | tib. */
    AGXW_G17_REASON_TIB = 44,
    /* Stage E: refused because the adapter admits no GPU producer for this
     * boot (J813 FULL start, no-producer state); status = kind, where = kind |
     * AGXW_UNIFIED_NP_WHERE_DECLARES_WRITES when a v6 write declaration rode along. */
    AGXW_G17_REASON_NO_PRODUCER = 45,
    /* FAILURE-MODES-user-present-path.md C2, SUBMIT: a present packet taken
     * by the user-present handler (the first 16, and every one whose fence
     * could not be queued). status = the queue result (0: queued, it retires
     * in order; else the adapter was poisoned); where = DXGK_SUBMITCOMMANDFLAGS
     * [15:0] | kind [23:16] (1 empty, 2 with DMA bytes) | a context was named
     * [24]; detail = fence << 32 | DmaBufferSize [31:16] |
     * DmaBufferUmdPrivateDataSize [15:0] (each saturating). */
    AGXW_G17_REASON_PRESENT_PACKET = 46,
    /* C3, SUBMIT: a present packet the TDR drain gate refused (status
     * INVALID_PARAMETER, as before); at counts 1, 2, 4, ...; where = flags,
     * detail = count << 32 | fence. */
    AGXW_G17_REASON_PRESENT_DRAIN = 47,
    /* C1, PRESENT: the call was refused (status, reason in where). */
    AGXW_G17_REASON_PRESENT_REFUSED = 48,
    /* FAILURE-MODES-user-present-path-2.md L4, SUBMIT: a v6 write range named
     * a page of a direct primary the display still references, and the write
     * set was refused STATUS_DEVICE_BUSY (as before; a record only). Counted
     * over all three sites; journalled at counts 1, 2, 4, ... status =
     * STATUS_DEVICE_BUSY, where = vm [7:0] | allocation display reference
     * held [8] | fallback record's display reference held [9] | site [11:10]
     * (agxw_g17_direct_primary_site: 1 and 2 are the race itself, the display
     * took the reference after the acquire passed); detail = count << 40 |
     * GPU VA >> 14 [39:0]. */
    AGXW_G17_REASON_DIRECT_PRIMARY_BUSY = 49,
    /* Q12 (the raw table page), BUILD_PAGING: a 16 KiB aperture address (a
     * parent entry, a FLUSH_TLB root or a SetRoot root: the only 16 KiB
     * callers) resolved to its raw pages because no page-table twin is bound
     * to it; the same address is returned as before (a record only). Counted;
     * journalled at counts 1, 2, 4, ... status 0, where = a twin was found [0]
     * | bound [1] | to this page [2] | at this generation [3] | aperture page
     * [31:8] (saturating); detail = count << 32 | raw physical >> 14 [31:0]
     * (saturating). A SetRoot that reaches it is refused afterwards as
     * RESOLVED_MISMATCH unless the desired root is that raw page. */
    AGXW_G17_REASON_RAW_TABLE_PAGE = 50,
    /* FAILURE-MODES-user-present-path-2.md part 4 (report-only case),
     * PRESENT: a flip of a standard primary with a sticky cause (quarantined,
     * or a failed CPU write) dropped under R1 because a non-snapshot surface
     * is cached; nothing it does moves the panel off that surface. Counted;
     * journalled at counts 1, 2, 4, ... status 0, where = the cause
     * (enum agxw_display_cwrc_cause), detail = count << 32 | flip generation
     * [31:0]. */
    AGXW_G17_REASON_STICKY_DROP = 51,
    /* BUILD_PAGING: a new page-table twin could not be had because the twin
     * reserve (4,096 records) is exhausted (rule B, B5/B28). Counted;
     * journalled at counts 1, 2, 4, ... status 0, where = the requesting
     * process's live twins [15:0] | the reserve's records in use [31:16]
     * (each saturating); detail = count << 32 | the process id [31:0] (0
     * for a request of no process). The adapter keeps the last one's
     * process id and ordinal (AGXW_PAGING_EVIDENCE_TWINS). */
    AGXW_G17_REASON_TWIN_RESERVE_EXHAUSTED = 52,
    /* SUBMIT / JOB_SUBMIT / SERVICE: a failure attributable to one device VM
     * was confined to it (AgxwLegacyGlobalLose=0, the default) instead of
     * losing the adapter: the VM is broken (every later submit of it is
     * refused, so dxgkrnl puts that device in error), the shared job and
     * every other VM go on. Journalled once per VM; status = the failure,
     * where = vm | ctx << 8 | site << 16 (enum agxw_g17r_contain_site in
     * AppleAgxWddmUnifiedRender.c), detail = contained count << 32 | fence. */
    AGXW_G17_REASON_CONTAINED = 53,
    /* SERVICE: the GPU had lost its power while suspended (hibernation) and
     * its firmware was started again; status = the result, where = what showed
     * the loss (AGXW_G17_POWER_LOST_*), detail = microseconds. */
    AGXW_G17_REASON_COLD_RESTART = 54,
    /* 55 is kept free for the restart after a SoC sleep. */
    /* SERVICE: AppleDisplay refused to unmap a destroyed surface, which keeps
     * its memory; status = the refusal, where = surfaces left, detail = the
     * display's surface handle. */
    AGXW_G17_REASON_SURFACE_KEPT = 56,
    /* JOB_SUBMIT: the first job after a COLD_RESTART; where = the PMP
     * handshake was done | (busy level sent << 1) | (fragment work << 2),
     * detail = microseconds since the restart. */
    AGXW_G17_REASON_COLD_FIRST_JOB = 57,
    /* SERVICE: the PMP answered the GPU handshake after a COLD_RESTART;
     * status = the call, where = its result, detail = microseconds since the
     * restart. */
    AGXW_G17_REASON_COLD_PMP = 58
};
/* AGXW_G17_REASON_DIRECT_PRIMARY_BUSY sites (where[11:10]). */
enum agxw_g17_direct_primary_site {
    AGXW_G17_DIRECT_PRIMARY_AT_ACQUIRE = 0,  /* AgxwPrimaryWritesAcquireLocked */
    AGXW_G17_DIRECT_PRIMARY_AT_PUBLISH = 1,  /* AgxwPrimaryWritesValidateLocked, CheckMapping */
    AGXW_G17_DIRECT_PRIMARY_AT_COMPLETE = 2  /* the same, from AgxwPrimaryWritesCompleteLocked */
};
/* AGXW_G17_REASON_SINGLE_PAGE verdicts (where[28:27]). */
enum agxw_g17_single_page_verdict {
    AGXW_G17_SINGLE_PAGE_INVALID = 0,  /* every entry invalid (unmap/eviction) */
    AGXW_G17_SINGLE_PAGE_REPEATED = 1, /* >= 2 identical 4-PFN groups: the cycle repeats */
    AGXW_G17_SINGLE_PAGE_ONE_GROUP = 2 /* one group: no repetition to observe */
};
enum agxw_g17_binding_mode {
    AGXW_G17_BINDING_SCRUB_ENFORCED = 1, /* hand-offs need the scrub (job item 91) */
    AGXW_G17_BINDING_UNSAFE_NO_SCRUB = 2 /* bring-up opt-out: 0.19.12.0's hand-off */
};
enum agxw_g17_fence_refusal {
    AGXW_G17_FENCE_STALE = 1,    /* NOTIFY: not newer than the last completed fence */
    AGXW_G17_FENCE_REPEATED = 2, /* SUBMIT: not newer than the last G17 fence accepted */
    AGXW_G17_FENCE_HELD = 3,     /* NOTIFY: a CPU-completed fence waits for this older G17 fence */
    AGXW_G17_FENCE_SUBSUMED = 4  /* NOTIFY: completed past it at the synchronized boundary */
};
struct agxw_g17_ddi_entry {
    uint32_t seq;
    uint16_t ddi;    /* enum agxw_g17_ddi */
    uint16_t reason; /* enum agxw_g17_ddi_reason */
    int32_t status;  /* NTSTATUS or core result */
    uint32_t where;  /* vm_id | ctx << 8 | context id << 16 */
    uint64_t detail;
};
struct agxw_g17_ddi_journal {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t capacity;
    uint32_t total; /* entries ever recorded; the ring keeps the last `capacity` */
    uint32_t lost;  /* a G17 failure made the adapter lost */
    int32_t sync_first; /* DxgkCbSynchronizeExecution: first and last status */
    int32_t sync_last;
    uint32_t sync_ok;
    uint32_t sync_fail;
    uint32_t dpc_true; /* DxgkCbQueueDpc results */
    uint32_t dpc_false;
    uint32_t notified; /* DMA_COMPLETED reported */
    uint32_t faults;   /* DMA_PAGE_FAULTED reported */
    uint32_t inflight;
    uint32_t shadow_live;
    uint32_t shadow_leases;
    uint32_t flush_tlb;
    uint32_t root_bits;
    uint32_t persisted; /* successful registry writes before this one */
    struct agxw_g17_ddi_entry entries[AGXW_G17_DDI_JOURNAL_ENTRIES];
};
void agxw_g17_ddi_journal_init(struct agxw_g17_ddi_journal *journal);
void agxw_g17_ddi_journal_record(struct agxw_g17_ddi_journal *journal, uint16_t ddi,
                                 uint16_t reason, int32_t status, uint32_t where,
                                 uint64_t detail);
/* AGXW_G17_REASON_JOB_POOL details; every field saturates at its width.
 * JOB_OPEN: hits [63:56], misses (live allocations) [55:48], live_us [47:0].
 * START: pass [63:56], blocks [55:48], 16 KiB pages [47:32], elapsed_us [31:0]. */
uint64_t agxw_g17_ddi_pool_detail(uint32_t hits, uint32_t misses, uint64_t live_us);
uint64_t agxw_g17_ddi_prewarm_detail(uint32_t pass, uint32_t blocks, uint64_t bytes,
                                     uint64_t elapsed_us);
/* AGXW_G17_REASON_SINGLE_PAGE. where: StartIndex [12:0], count [26:13]
 * (saturating), verdict [28:27], Use64KBPages [29], Repeat [30],
 * InitialUpdate [31]; StartIndex/count are in the update's own entry units.
 * detail: first PFN (PA >> 12) [35:0], the leaf's base VA >> 25 [52:36]
 * (VA = base + StartIndex * entry size), AllocationOffsetInBytes >> 12
 * [63:53] (saturating at 0x7ff). */
uint32_t agxw_g17_ddi_single_page_where(uint32_t start_index, uint32_t count,
                                        uint32_t verdict, uint32_t flags);
uint64_t agxw_g17_ddi_single_page_detail(uint64_t first_pa, uint64_t leaf_base_va,
                                         uint64_t allocation_offset);
/* AGXW_G17_REASON_PAGING_DROPPED. where: operation [7:0], level [9:8],
 * flags [13:10], refusal detail [21:14], the process's dropped count [31:22]
 * (saturating). detail: first VA [41:0], count [55:42] (saturating),
 * DriverProtection [59:56], hAllocation present [60], hardware twin left
 * unwritten because the VA could not be placed [61], SINGLE_PAGE [62]. */
uint32_t agxw_g17_ddi_drop_where(uint32_t operation, uint32_t level, uint32_t flags,
                                 uint32_t detail, uint32_t process_count);
uint64_t agxw_g17_ddi_drop_detail(uint64_t va, uint32_t count, uint64_t driver_protection,
                                  int has_allocation, int hardware_skipped, int single_page);
/* AGXW_G17_REASON_BINDS_DROPPED detail, from the process's first drop:
 * VA [41:0], refusal detail [49:42], operation [55:50], flags [59:56],
 * level [61:60]. */
uint64_t agxw_g17_ddi_binds_dropped_detail(uint64_t va, uint32_t detail, uint32_t operation,
                                           uint32_t flags, uint32_t level);

/* ---- FAILURE-MODEL.md A9: a G17 fence not reported within TdrDelay ---- */
/* The node is serial, so the packet dxgkrnl times is the oldest G17 fence not
 * yet reported: the fence ring's head. The probe follows that head from the
 * moment it became the head, counts the poll's service passes, keeps the last
 * agxw_g17_job_service result for it, and reports each threshold once per
 * head. Times are 100 ns ticks (KeQueryInterruptTime). Pure; the miniport
 * serializes it under DeviceLock. */
#define AGXW_G17_STALL_FIRST_MS 700u
#define AGXW_G17_STALL_SECOND_MS 1500u
#define AGXW_G17_STALL_FIRST 0x1u  /* threshold masks (agxw_g17_stall_pass) */
#define AGXW_G17_STALL_SECOND 0x2u
#define AGXW_G17_STALL_UNSERVICED INT32_C(-128) /* last_result before any service call */
struct agxw_g17_stall_probe {
    uint64_t since;      /* when `fence` became the head */
    uint32_t armed;      /* 0: the ring is empty */
    uint32_t fence;
    uint32_t slot;       /* the VM slot that owns it (follows a relocation) */
    uint32_t marks;      /* thresholds already reported for this head */
    uint32_t passes;     /* service passes since it became the head */
    int32_t last_result; /* last agxw_g17_job_service result for (slot, fence) */
    uint32_t serviced;   /* agxw_g17_job_service calls for (slot, fence) */
    uint32_t reserved;
};
/* After every fence-ring change. A different head (or none) re-arms the probe;
 * the same head keeps its time and marks (a submit queued behind a stuck
 * head must not restart its clock) and only takes the new slot. */
void agxw_g17_stall_follow(struct agxw_g17_stall_probe *probe, int has_head, uint32_t fence,
                           uint32_t slot, uint64_t now);
/* agxw_g17_job_service returned `result` for the generation tagged `fence` on
 * `slot`; recorded only when that is the head. */
void agxw_g17_stall_serviced(struct agxw_g17_stall_probe *probe, uint32_t slot, uint32_t fence,
                             int32_t result);
/* One service pass at `now` while armed: counts it, sets *elapsed_ms (time
 * since the head, saturating) and returns the thresholds crossed for the
 * first time (both at once when the pass came late); 0 when disarmed. */
uint32_t agxw_g17_stall_pass(struct agxw_g17_stall_probe *probe, uint64_t now,
                             uint32_t *elapsed_ms);
/* What the job core exposes cheaply about the generation in flight
 * (agxw_g17_job_stall_progress; all zero without a published job). */
struct agxw_g17_stall_progress {
    uint32_t stage;          /* enum agxw_g17_job_stage */
    uint32_t phase;          /* enum agxw_g17_job_phase: 1 only the TA record out, 2 both */
    uint32_t generation;     /* in flight, else the last retired */
    uint32_t faulted;        /* the job or the session */
    uint32_t polls;          /* agxw_g17_job_service calls for that generation */
    uint32_t outer[3];       /* CL_2 consumers A, B and the host producer */
    uint32_t outer_head;     /* where all three stand once the records are consumed */
    uint32_t inner[6];       /* TA +0, +0x30, +0x40; fragment +0, +0x30, +0x40 */
    uint32_t inner_head;     /* where all six stand once the generation retired */
    uint32_t ta_stamp;       /* signals STAMPS_A + 10 * 4 */
    uint32_t fragment_stamp; /* signals STAMPS_A + 11 * 4 */
    uint32_t expected_stamp; /* generation * 0x100 */
    uint32_t submitted;      /* signals +0 */
    uint32_t completed;      /* firmware scheduler: job graph SCHEDULER + 0xc */
    uint32_t linked;         /* SCHEDULER + 0x94 */
    uint32_t reserved;
    uint64_t ta_end;         /* job graph TIMESTAMPS + 8: the TA end timestamp */
    uint64_t signalled;      /* boot signalled[0]: bit 10 queue 10 (TA), bit 11 queue 11 */
};
/* SERVICE / STALL and the first-pass SERVICE / OK record (whose status is
 * never 0; a retirement's is). Saturating fields:
 *   status: elapsed_ms [31:16], last service result [15:12] (0 IDLE,
 *           1 PENDING, 2 RETIRED, 0xf none yet), service passes [11:0].
 *   detail: outer[0..2] low bytes [63:40]; inner[0..5] low nibbles [39:16];
 *           stage [15:11]; phase [10:9]; faulted [8]; TA stamp == expected
 *           [7]; fragment stamp == expected [6]; TA end timestamp landed [5];
 *           scheduler completed [4:3]; linked != 0 [2]; signalled bits
 *           11:10 [1:0]. */
int32_t agxw_g17_ddi_stall_status(const struct agxw_g17_stall_probe *probe, uint32_t elapsed_ms);
uint64_t agxw_g17_ddi_stall_detail(const struct agxw_g17_stall_progress *progress);
/* Failure after publication: stop GFX then GFX1, retain everything, refuse
 * all later work. Records `status`/`detail` if no failure was recorded. */
void agxw_g17_boot_fault(struct agxw_g17_boot *boot, int status, uint64_t detail);

/* Encodings (exported for the replay and trace decoders). */
uint64_t agxw_g17_initdata_doorbell(uint64_t root_va, int *valid);
uint32_t agxw_g17_counters(const struct agxw_g17_boot *boot, uint32_t out[6]);

/* Host performance effort floor (Linux M5 parity: RegionC + 0xe4, 16.16 fixed
 * point 0..0x10000). Writing 0x10000 lifts GFX1 from idle P1 (338 MHz) up to
 * full M5 boost (P12, 1578 MHz) during active work; writing 0 returns to idle. */
#define AGXW_G17_EFFORT_MAX UINT32_C(0x10000)
int agxw_g17_boot_set_effort(struct agxw_g17_boot *boot, uint32_t effort);
int agxw_g17_boot_set_pstate_cap(struct agxw_g17_boot *boot, uint32_t cap_x100,
                                 uint32_t power_cap_mw);

/* Live 25G76 HwDataA telemetry read from shared object 3 (read-only). */
struct agxw_g17_perf_snapshot {
    uint32_t actual_pstate;
    uint32_t tgt_pstate;
    uint32_t max_pstate;
    uint32_t freq_mhz;
    uint32_t max_freq_mhz;
    uint32_t voltage_mv;
    uint32_t max_voltage_mv;
    uint32_t limiter_mask;
    uint32_t limiter_limit;
    uint32_t freq_f32_bits;
    uint32_t gpu_power_mw;
    uint32_t temp_c_raw;
    uint32_t effort;
};
int agxw_g17_boot_read_perf(const struct agxw_g17_boot *boot,
                            struct agxw_g17_perf_snapshot *out);

#if defined(__cplusplus)
}
#endif
#endif
