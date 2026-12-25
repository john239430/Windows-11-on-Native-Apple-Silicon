/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_ISP_CORE_H
#define NTASI_APPLE_ISP_CORE_H

/*
 * Apple ISP (FaceTime camera image signal processor) coprocessor contract,
 * host-testable seam, for J414s / T6020.
 *
 * Ported from the GPL-2.0 Linux driver drivers/media/platform/apple/isp/ at
 * Asahi linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd, plus the J414s
 * device tree.  Only register offsets, the boot step ordering and the mode
 * table are reproduced -- see LICENSES.md.
 *
 * ==========================================================================
 * THE ONE RULE THAT MUST NOT BE BROKEN
 * ==========================================================================
 * J414s uses the IMX558 sensor in "config 0 only" mode.  Every other sensor
 * configuration on this machine enables MLVNR, which is ML noise reduction that
 * runs on the Apple Neural Engine -- and *the ISP firmware crashes* if a config
 * requiring ANE is selected without an ANE driver present.  There is no ANE
 * driver on Linux and there is certainly none here.
 *
 * arch/arm64/boot/dts/apple/t602x-j414-j416.dtsi:146-152 deletes the inherited
 * J314 preset table entirely and includes isp-imx558-cfg0.dtsi instead, whose
 * header says:
 *
 *     These platforms enable MLVNR for all configs except #0, which we don't
 *     support. Config #0 is an uncropped square 1920x1920 sensor, with dark
 *     corners. Therefore, we synthesize common resolutions by using crop/scale
 *     while always choosing config #0.
 *
 * CISP_CMD_CH_INFO_GET will report more than one preset and the firmware will
 * accept a higher config index, then crash mid-stream with no host-side
 * diagnostic.  ntasi_isp_mode_config_index() therefore returns 0 for every mode
 * and ntasi_isp_config_index_is_permitted() rejects everything else.
 *
 * No MMIO, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- T6020 resource geometry (t602x-die0.dtsi:562-578) ------------------- */

#define NTASI_ISP_COPROC_BASE 0x384000000ull
#define NTASI_ISP_COPROC_SIZE 0x2000000u
#define NTASI_ISP_MBOX_BASE   0x386104000ull
#define NTASI_ISP_MBOX_SIZE   0x100u
#define NTASI_ISP_GPIO_BASE   0x386104170ull
#define NTASI_ISP_GPIO_SIZE   0x100u
#define NTASI_ISP_MBOX2_BASE  0x3861043f0ull
#define NTASI_ISP_MBOX2_SIZE  0x100u
#define NTASI_ISP_AIC_IRQ     569u
/* apple,dart-vm-size */
#define NTASI_ISP_DART_VM_SIZE 0xa0000000ull
/* apple,platform-id -- J414/J416 override, NOT the J314 value of 3 */
#define NTASI_ISP_J414S_PLATFORM_ID 7u

/*
 * The T6020 hardware descriptor's PMU base (isp-drv.c:515) is
 * pmgr_east + 0x4000, i.e. exactly the address of ps_isp_cpu.  Kept here as an
 * independent cross-check of the pmgr_east base.
 */
#define NTASI_ISP_PMU_BASE 0x290284000ull
#define NTASI_ISP_PMGR_EAST_BASE 0x290280000ull

/* -- firmware carveout (live ADT, sha256 93d96b4a...) --------------------- */
/*
 * The ISP firmware is placed in DRAM by the Apple boot chain and the OS only
 * resets and starts the core (isp0 `pre-loaded = 1`).  These are the exact
 * `segment-ranges` values from the pinned J414s capture; see
 * drivers/AppleIsp/README.md section 0.5 and
 * tools/verify-j414s-av-adt.py --section isp.
 *
 * Mu MUST keep this physical range out of the UEFI memory map.  If Windows is
 * ever handed it as conventional memory the firmware image is destroyed before
 * the driver ever runs, and the observable symptom (per AsahiLinux/linux#385)
 * is a plain "failed to init iommu: -19" with no other clue.
 *
 * Note the IOVA image is contiguous while the physical backing is NOT: there
 * is a 0x63c000 hole between __TEXT and __DATA.  Reserve the union.
 */
#define NTASI_ISP_DRAM_BASE 0x10000000000ull

#define NTASI_ISP_FW_TEXT_PHYS 0x100009fc000ull
#define NTASI_ISP_FW_TEXT_SIZE 0x934000u
#define NTASI_ISP_FW_TEXT_IOVA 0x0u

#define NTASI_ISP_FW_DATA_PHYS 0x1000196c000ull
#define NTASI_ISP_FW_DATA_SIZE 0x314000u
#define NTASI_ISP_FW_DATA_IOVA 0x934000u

/* Union of both segments -- what Mu must reserve. */
#define NTASI_ISP_FW_CARVEOUT_PHYS 0x100009fc000ull
#define NTASI_ISP_FW_CARVEOUT_END  0x10001c80000ull
#define NTASI_ISP_FW_CARVEOUT_SIZE 0x1284000u

/* Total IOVA span the three mirrored DART instances must cover. */
#define NTASI_ISP_FW_IOVA_SPAN 0xc48000u

/* DART page geometry: page_shift 14, pa_width 42, sid_count 16. */
#define NTASI_ISP_DART_PAGE_SIZE 0x4000u

/* -- coproc registers (isp-regs.h) -------------------------------------- */

#define NTASI_ISP_COPROC_FABRIC_0 0x738u
#define NTASI_ISP_COPROC_FABRIC_1 0x798u
#define NTASI_ISP_COPROC_FABRIC_2 0x7f8u
#define NTASI_ISP_COPROC_FABRIC_3 0x858u
#define NTASI_ISP_COPROC_RVBAR    0x1050000u
#define NTASI_ISP_COPROC_EDPRCR   0x1010310u
#define NTASI_ISP_COPROC_CONTROL  0x1400044u
#define NTASI_ISP_COPROC_STATUS   0x1400048u
#define NTASI_ISP_COPROC_IRQ_MASK_0 0x1400a00u
#define NTASI_ISP_COPROC_IRQ_MASK_STRIDE 4u
#define NTASI_ISP_COPROC_IRQ_MASK_COUNT  6u
/* Polled during reset but unnamed in isp-regs.h (isp-fw.c:241-249). */
#define NTASI_ISP_COPROC_POLL_A 0x818u
#define NTASI_ISP_COPROC_POLL_B 0x81cu

#define NTASI_ISP_COPROC_CONTROL_RUN 0x10u
/*
 * isp-fw.c polls STATUS for this before trusting a reset.
 *
 * VERIFIED, and it is 0x3 -- isp-fw.c:24 `#define ISP_COPROC_IN_WFI 0x3`, used
 * as `if (status & ISP_COPROC_IN_WFI)`, i.e. a two-bit mask where either bit
 * counts.  An earlier revision of this header carried 0x4, which would have
 * made the reset poll wait for a bit the firmware never sets and time out into
 * a spurious -ENODEV.  Corrected against the source, with a test that pins it.
 */
#define NTASI_ISP_COPROC_IN_WFI 0x3u

#define NTASI_ISP_MBOX_IRQ_INTERRUPT 0x00u
#define NTASI_ISP_MBOX_IRQ_ENABLE    0x04u
#define NTASI_ISP_MBOX2_IRQ_DOORBELL 0x00u
#define NTASI_ISP_MBOX2_IRQ_ACK      0x0cu

/*
 * The ISP_GPIO_* registers are not pinctrl GPIOs.  They are scratch words the
 * host and firmware use to hand each other magic numbers during boot.
 */
#define NTASI_ISP_GPIO_0 0x00u
#define NTASI_ISP_GPIO_7 0x1cu
#define NTASI_ISP_GPIO_COUNT 8u
#define NTASI_ISP_GPIO_CLOCK_EN 0x20u

/* The firmware's stage-1 "I am alive" token (isp-fw.c:315). */
#define NTASI_ISP_FW_MAGIC_STAGE1 0x8042006u

/* Firmware surface sizes (isp-fw.c:21-22). */
#define NTASI_ISP_FIRMWARE_IPC_SIZE  0x1c000u
#define NTASI_ISP_FIRMWARE_DATA_SIZE 0x28000u
/* Poll budget: 1000 tries at 1 ms (isp-fw.c:18-19). */
#define NTASI_ISP_FIRMWARE_MAX_TRIES 1000u
#define NTASI_ISP_FIRMWARE_MDELAY_MS 1u
/* static_assert'ed sizes (isp-fw.c:138, :149). */
#define NTASI_ISP_BOOTARGS_SIZE  0x180u
#define NTASI_ISP_CHAN_DESC_SIZE 0x100u

/* -- power domains, in the order the binding says they must be enabled --- *
 *
 * The (never-committed) upstream binding says of power-domains: "All necessary
 * power domains. Driver will enable them in order".  So the DT order is a
 * contract.  All offsets are within pmgr_east.
 *
 * VERIFIED first-hand 2026-07-30 against the pinned live ADT capture, not just
 * against Asahi's transcription.  /arm-io/pmgr's own device table resolves
 * (device name -> ps register address, computed as
 *  pmgr.reg[ps-regs[psreg].reg] + ps-regs[psreg].offset + psidx * 8):
 *
 *   id 145  ISP_SYS  -> 0x2902801c8      parent AFNC2_LW1 (id 134, on at boot)
 *   id 310  ISP_CPU  -> 0x290284000      parent ISP_SYS
 *   id 311  ISP_FE   -> 0x290284008      parent ISP_SYS
 *   id 312  DPRX     -> 0x290284010      parent ISP_SYS
 *   id 313  ISP_VIS  -> 0x290284018      parent ISP_FE
 *   id 314  ISP_BE   -> 0x290284020      parent ISP_FE
 *   id 315  ISP_RAW  -> 0x290284028      parent ISP_FE
 *   id 316  ISP_CLR  -> 0x290284030      parent ISP_BE
 *
 * All eight are `on = False` in the ADT, i.e. gated at boot; the OS must raise
 * them.  The parent graph independently justifies the DT enable order: every
 * domain's parent appears earlier in the list than the domain itself.
 */
#define NTASI_ISP_PS_ISP_SYS 0x1c8u /* parent, enabled by isp-common.dtsi */
#define NTASI_ISP_PS_ISP_CPU 0x4000u
#define NTASI_ISP_PS_ISP_FE  0x4008u
#define NTASI_ISP_PS_DPRX    0x4010u
#define NTASI_ISP_PS_ISP_VIS 0x4018u
#define NTASI_ISP_PS_ISP_BE  0x4020u
#define NTASI_ISP_PS_ISP_RAW 0x4028u
#define NTASI_ISP_PS_ISP_CLR 0x4030u
#define NTASI_ISP_PS_COUNT   7u

/*
 * The ADT-sized pmgr_east window that isp0 itself publishes as its `reg`
 * index 1: 0x290280000 + 0x4034.  That length is not arbitrary -- 0x4034 is
 * exactly one byte past the last ISP power-state register (ps_isp_clr at
 * 0x4030), so Apple's own description confirms both the base and that all
 * seven live inside this window.
 */
#define NTASI_ISP_PMGR_WINDOW_SIZE 0x4034u

/*
 * pmgr power-state register encoding, shared with AppleMcaAudio (the same
 * pmgr_east block).  TARGET_PS is written, ACTUAL_PS is polled.
 */
#define NTASI_ISP_PMGR_TARGET_PS_MASK  0x0000000fu
#define NTASI_ISP_PMGR_ACTUAL_PS_MASK  0x000000f0u
#define NTASI_ISP_PMGR_ACTUAL_PS_SHIFT 4u
#define NTASI_ISP_PMGR_PS_ACTIVE       0xfu
#define NTASI_ISP_PMGR_PS_PWRGATE      0x0u

/* The seven domains in DT order: cpu, fe, dprx, vis, be, clr, raw. */
extern const uint32_t ntasi_isp_power_domain_order[NTASI_ISP_PS_COUNT];

/*
 * The parent of each entry of ntasi_isp_power_domain_order, expressed as an
 * index into that same array, or NTASI_ISP_PS_PARENT_ROOT when the parent is
 * ps_isp_sys (which is outside the array and is raised first).  Derived from
 * the live ADT's pmgr parent graph; the test asserts that every parent index is
 * strictly less than its child's, which is what makes the DT order safe.
 */
#define NTASI_ISP_PS_PARENT_ROOT 0xffu
extern const uint8_t ntasi_isp_power_domain_parent[NTASI_ISP_PS_COUNT];

/*
 * Four extra ISP-adjacent power gates the live ADT lists in isp0's own
 * `power-gates` property that Asahi's DT does NOT model:
 *   id 124..127  ISPSENS0..3 -> pmgr_east + 0x128/0x130/0x138/0x140
 * plus two entries with no power-state register at all (479 ISP-SYS-V,
 * 480 ISP-SOC-VNOM -- voltage/perf records, `no_ps = True`).
 *
 * ASSUMED, deliberately: the driver does NOT touch these.  Asahi streams video
 * on this exact machine without them, and CISP_CMD_SET_ISP_PMU_BASE hands the
 * firmware pmgr_east + 0x4000 precisely so it can gate its own sub-blocks.
 * They are recorded here so that a future "the sensor never lights up" bug has
 * somewhere to start rather than being re-derived from scratch.
 */
#define NTASI_ISP_PS_ISPSENS0 0x128u
#define NTASI_ISP_PS_ISPSENS1 0x130u
#define NTASI_ISP_PS_ISPSENS2 0x138u
#define NTASI_ISP_PS_ISPSENS3 0x140u
#define NTASI_ISP_PS_SENSOR_COUNT 4u
extern const uint32_t ntasi_isp_sensor_power_gates[NTASI_ISP_PS_SENSOR_COUNT];

/* -- firmware version pairing (isp-drv.c:226-281) ----------------------- */

enum ntasi_isp_firmware_version {
    NTASI_ISP_FW_UNKNOWN = 0,
    NTASI_ISP_FW_12_3,
    NTASI_ISP_FW_12_4,
    NTASI_ISP_FW_13_5,
};

/*
 * Map an (a,b,c) firmware version triple to a supported generation, exactly as
 * isp_read_fw_version() does.  Anything else is UNKNOWN, and a Windows driver
 * should fail closed on UNKNOWN rather than guess: the command structure layout
 * depends on it.  A shipping M2 Pro pairs as 13.5.0.
 */
enum ntasi_isp_firmware_version ntasi_isp_firmware_version(uint32_t a, uint32_t b,
                                                          uint32_t c);

/* -- ISP command ids used by the bring-up (isp-cmd.h) ------------------- */

#define NTASI_ISP_CMD_START                    0x0000u
#define NTASI_ISP_CMD_FLICKER_SENSOR_SET       0x0024u
#define NTASI_ISP_CMD_CH_START                 0x0100u
#define NTASI_ISP_CMD_CH_BUFFER_RETURN         0x0104u
#define NTASI_ISP_CMD_CH_CAMERA_CONFIG_SELECT  0x0107u
#define NTASI_ISP_CMD_CH_INFO_GET              0x010du
#define NTASI_ISP_CMD_CH_SET_FILE_LOAD         0x0111u

/* -- the J414s mode table (isp-imx558-cfg0.dtsi) ------------------------ */

struct ntasi_isp_mode {
    uint16_t output_width;
    uint16_t output_height;
    uint16_t input_width;   /* always 1920 */
    uint16_t input_height;  /* always 1920 */
    uint16_t crop_x;
    uint16_t crop_y;
    uint16_t crop_width;
    uint16_t crop_height;
    bool     landscape;
};

#define NTASI_ISP_J414S_MODE_COUNT 10u
extern const struct ntasi_isp_mode ntasi_isp_j414s_modes[NTASI_ISP_J414S_MODE_COUNT];

/* The sensor's native square resolution -- every mode crops from this. */
#define NTASI_ISP_J414S_SENSOR_DIM 1920u

/*
 * The config index for any mode on this machine.  Always 0.  See the header
 * comment: any other value crashes the ISP firmware.
 */
uint32_t ntasi_isp_mode_config_index(uint32_t mode_index);

/* True only for config index 0. */
bool ntasi_isp_config_index_is_permitted(uint32_t config_index);

/*
 * Count the landscape-only modes.  Asahi shipped all ten and spent nine months
 * on application bugs caused by portrait modes being picked as "the biggest"
 * (AsahiLinux/linux#384).  A Windows driver should publish landscape only.
 */
uint32_t ntasi_isp_landscape_mode_count(void);

/*
 * The ISP writes with a 64-byte-aligned stride.  A KS_VIDEOINFOHEADER2 must
 * carry this as bytesperline; assuming width*bpp produces green diagonal
 * artefacts (documented by the Asahi author).
 */
#define NTASI_ISP_STRIDE_ALIGN 64u
uint32_t ntasi_isp_stride(uint32_t width, uint32_t bytes_per_pixel);

/*
 * The five landscape entries of the mode table, in table order, as indices.
 * These are the only modes a Windows capture filter should publish -- see the
 * README and drivers/AppleIsp/README.md section 6, trap 2.
 */
#define NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT 5u
extern const uint8_t ntasi_isp_j414s_landscape_modes[NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT];

/*
 * Frame geometry for the one pixel format the ISP produces.
 *
 * isp-v4l2.c:432-453 (isp_set_preset) is unambiguous: two planes, both strides
 * ALIGN(output_width, 64), plane 0 = stride * height, plane 1 = stride * height
 * / 2 (interleaved, vertically subsampled UV).  That is NV12.  The Asahi author
 * left a comment hoping every sensor uses NV12; on this machine it is the only
 * thing the driver ever configures, via
 * CISP_CMD_CH_OUTPUT_CONFIG_SET(format = CISP_OUTPUT_FORMAT_YUV_2PLANE).
 *
 * Note plane 1's stride is the *luma* stride, not half of it: the chroma plane
 * has half as many rows but the same number of bytes per row, because U and V
 * are interleaved.  Getting that wrong halves the image and is exactly the
 * class of bug the green-diagonals report describes.
 */
#define NTASI_ISP_PLANE_COUNT 2u

struct ntasi_isp_frame_geometry {
    uint32_t width;
    uint32_t height;
    uint32_t plane_count;
    uint32_t stride[NTASI_ISP_PLANE_COUNT];
    uint32_t plane_size[NTASI_ISP_PLANE_COUNT];
    uint32_t plane_offset[NTASI_ISP_PLANE_COUNT];
    uint32_t total_size;
};

/*
 * Compute the NV12 geometry for one output size.  Returns false (and leaves
 * *out untouched) for a zero dimension, an odd height, or anything that would
 * overflow 32 bits.  The odd-height rejection is not pedantry: plane 1 is
 * height/2 rows and an odd height silently loses the last chroma row.
 */
bool ntasi_isp_nv12_geometry(uint32_t width, uint32_t height,
                             struct ntasi_isp_frame_geometry *out);

/* Same, for mode_index into ntasi_isp_j414s_modes. */
bool ntasi_isp_mode_geometry(uint32_t mode_index,
                             struct ntasi_isp_frame_geometry *out);

/* -- T6020 hardware descriptor (isp-drv.c:513-533) ----------------------- *
 *
 * These are NOT host MMIO.  Every one of them is a *payload value* sent to the
 * ISP firmware over the IO channel -- CISP_CMD_SET_ISP_PMU_BASE (0x0011),
 * CISP_CMD_SET_DSID_CLR_REG_BASE (0x3205) and CISP_CMD_PMP_CTRL_SET (0x001c) --
 * so the host never maps them and they need no _CRS entry.  (An earlier draft
 * of drivers/AppleIsp/README.md section 1 claimed they "would need their
 * own _CRS entries"; isp-cmd.c:114-173 shows they are command arguments.)
 */
#define NTASI_ISP_T6020_DSID_CLR_BASE0  0x200f14000ull
#define NTASI_ISP_T6020_DSID_CLR_RANGE0 0x1000u
#define NTASI_ISP_T6020_DSID_COUNT      1u
#define NTASI_ISP_T6020_CLOCK_SCRATCH     0x28e3d10a8ull
#define NTASI_ISP_T6020_CLOCK_BASE        0x0ull
#define NTASI_ISP_T6020_CLOCK_BIT         0x0u
#define NTASI_ISP_T6020_CLOCK_SIZE        0x8u
#define NTASI_ISP_T6020_BANDWIDTH_SCRATCH 0x28e3d1200ull
#define NTASI_ISP_T6020_BANDWIDTH_BASE    0x0ull
#define NTASI_ISP_T6020_BANDWIDTH_BIT     0x0u
#define NTASI_ISP_T6020_BANDWIDTH_SIZE    0x8u
/* .scl1 = true and .lpdp = true for T6020: the SCL1 command variants are used
 * and the DisplayPort receiver needs its tuning command. */
#define NTASI_ISP_T6020_SCL1 1
#define NTASI_ISP_T6020_LPDP 1
/* isp_ch_configure_capture(): isp_cmd_ch_lpdp_hs_receiver_tuning_set(ch, 1, 15) */
#define NTASI_ISP_LPDP_TUNING_UNK1 1u
#define NTASI_ISP_LPDP_TUNING_UNK2 15u
/* ISP_META_SIZE_T8112 -- T6020 has .gen = ISP_GEN_T8112 (isp-drv.h:25). */
#define NTASI_ISP_META_SIZE 0x4840u
/* ISP_MAX_BUFFERS: the firmware times out if more buffers are submitted than
 * the pool config declared (isp-v4l2.c:234-240). */
#define NTASI_ISP_MAX_BUFFERS 16u
#define NTASI_ISP_MIN_BUFFERS 2u
/*
 * Frame rate.  isp-cam.h:6-8 gives NUM = 256, DEN = 7680, DEN2 = 3840, i.e. a
 * fixed-point rate in 1/256 fps units: 7680/256 = 30 fps maximum and
 * 3840/256 = 15 fps minimum, both handed to CISP_CMD_CH_AE_FRAME_RATE_MAX_SET
 * and _MIN_SET.  The reference driver reports 30 fps to userspace and refuses
 * frame-rate sets outright ("No use. Plus floats.").
 *
 * KS wants a 100 ns AvgTimePerFrame, so 30 fps is 333333.
 */
#define NTASI_ISP_FRAME_RATE_NUM      256u
#define NTASI_ISP_FRAME_RATE_DEN_MAX  7680u
#define NTASI_ISP_FRAME_RATE_DEN_MIN  3840u
#define NTASI_ISP_FRAME_RATE_FPS_MAX  30u
#define NTASI_ISP_FRAME_RATE_FPS_MIN  15u
#define NTASI_ISP_FRAME_INTERVAL_100NS 333333u

/* -- the reset / stage-1 boot step list -------------------------------- *
 *
 * Modelled as data so the driver's sequence and the tests agree on it, and so
 * the ordering is reviewable without reading MMIO code.
 */
enum ntasi_isp_boot_step {
    NTASI_ISP_STEP_POWER_DOMAINS = 0,  /* raise the seven domains, in order */
    NTASI_ISP_STEP_GPIO_CLOCK_EN,      /* gpio[0x20] = 1 */
    NTASI_ISP_STEP_RESET_EDPRCR,       /* coproc[0x1010310] = 2 */
    NTASI_ISP_STEP_RESET_FABRIC,       /* coproc[FABRIC_0..3] = 0xff00ff */
    NTASI_ISP_STEP_RESET_IRQ_MASKS,    /* coproc[IRQ_MASK_0..5] = 0xffffffff */
    NTASI_ISP_STEP_RESET_POLL_818,     /* poll coproc[0x818] == 0, <=128 */
    NTASI_ISP_STEP_RESET_POLL_81C,     /* poll coproc[0x81c] == 0, <=128 */
    NTASI_ISP_STEP_RESET_WAIT_WFI,     /* poll STATUS & IN_WFI */
    NTASI_ISP_STEP_CLEAR_GPIOS,        /* gpio[0..7] = 0 */
    NTASI_ISP_STEP_MBOX_IRQ_DISABLE,   /* mbox[IRQ_ENABLE] = 0 */
    NTASI_ISP_STEP_CONTROL_ZERO,       /* coproc[CONTROL] = 0 */
    NTASI_ISP_STEP_CONTROL_RUN,        /* coproc[CONTROL] = 0x10 */
    NTASI_ISP_STEP_WAIT_MAGIC,         /* poll gpio[7] == 0x8042006 */
    NTASI_ISP_STEP_COUNT
};

/* A short human-readable name for each step, for telemetry. */
const char *ntasi_isp_boot_step_name(enum ntasi_isp_boot_step step);

/* Byte offset of ISP_GPIO_<n>. */
/*
 * True when [base, base+size) overlaps the ISP firmware carveout at all.
 *
 * This is the fail-closed gate for blocker #1 in
 * drivers/AppleIsp/README.md section 7.  Walk the UEFI memory map that Mu
 * handed us and call this for every descriptor Windows is allowed to allocate
 * from.  Any hit means the firmware image is already gone -- or will be as soon
 * as the allocator gets busy -- and the driver must refuse to start the
 * coprocessor rather than reset it into a destroyed image.
 *
 * `size == 0` never overlaps.  Overflow of base+size is treated as overlapping,
 * because a descriptor that wraps the address space is not something to trust.
 */
bool ntasi_isp_range_hits_firmware_carveout(uint64_t base, uint64_t size);

/* True when the range fully contains the carveout, i.e. reserving it is
 * sufficient.  Used to validate that Mu actually did reserve it. */
bool ntasi_isp_range_covers_firmware_carveout(uint64_t base, uint64_t size);

uint32_t ntasi_isp_gpio_offset(uint32_t index);

/* Byte offset of ISP_COPROC_IRQ_MASK_<n>. */
uint32_t ntasi_isp_irq_mask_offset(uint32_t index);

/* -- H17 / IMX958 setfile validation and lens-shading stride fixup -------- *
 *
 * Clean-room implementation matching the public Linux apple-isp driver
 * (isp_setfile_fixup_h17 in drivers/media/platform/apple/isp/isp-cam.c).
 * Raw macOS / aurora-installer setfiles (apple/isp_2224_01XX.dat, magic
 * 0x22240106 big-endian) carry non-zero row strides (2 * width) in lens
 * shading descriptor records (tags 0xc003, 0xc01b, 0xc01c, 0xc01f, 0xc021)
 * that H17 firmware expects cleared before CH_SET_FILE_LOAD.
 */
#define NTASI_ISP_SETFILE_MAGIC_IMX958 0x22240106u
/* Additional IMX958 module tunings (Linux isp_setfiles[] ISP_IMX958_2226_0x).
 * 2226_02 matches J815's IMX958 module and avoids dark corners seen with 2224_01.
 * These files already use the H17-native form, so the stride fixup leaves them unchanged. */
#define NTASI_ISP_SETFILE_MAGIC_IMX958_2226_01 0x22260101u
#define NTASI_ISP_SETFILE_MAGIC_IMX958_2226_02 0x22260201u
#define NTASI_ISP_SETFILE_MIN_SIZE     0x20u

bool ntasi_isp_setfile_is_imx958(const uint8_t *buf, size_t len);
uint32_t ntasi_isp_setfile_fixup_h17(uint8_t *buf, size_t len);
uint32_t ntasi_isp_setfile_chain_end(const uint8_t *buf, size_t len);

#endif /* NTASI_APPLE_ISP_CORE_H */
