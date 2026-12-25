/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G14_V27_2_ABI_H
#define AGXW_G14_V27_2_ABI_H
/*
 * J313 (T8103, Apple M1 G13G, macOS 27.2.1 / 26B131 / RTKit v12) firmware ABI
 * constants, wire layouts, and precomputed T8103 power/controller constants.
 *
 * WDK-free, zero floating-point, strict-alignment safe.
 * Ported from hardware-verified Linux asahi g14_v27_2 backend
 * (GPL-2.0-only OR MIT, MIT option used):
 *   - drivers/gpu/drm/asahi/gpu/v27_2.rs
 *   - drivers/gpu/drm/asahi/g14_v27_2.rs
 *   - drivers/gpu/drm/asahi/g14_v27_2_abi.rs
 *   - drivers/gpu/drm/asahi/g14_v27_2_render.rs
 *   - drivers/gpu/drm/asahi/hw/t8103.rs
 *   - arch/arm64/boot/dts/apple/t8103.dtsi
 */
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* ---- T8103 (G13G) hardware windows & PMGR ------------------------------------------ */

#define G14V27_SGX_BASE UINT64_C(0x204000000)
#define G14V27_SGX_SIZE UINT64_C(0x1000000)
#define G14V27_ASC_BASE UINT64_C(0x206400000)
#define G14V27_ASC_SIZE UINT64_C(0x40000)
#define G14V27_PMGR_BASE UINT64_C(0x23b700000)
#define G14V27_PMGR_SIZE UINT64_C(0x1000)

/* Firmware segment sizes for J313 T8103 26B131 (Aura / GPUF.asl). */
#define G14V27_TEXT_SIZE UINT64_C(0x50000)
#define G14V27_DATA_SIZE UINT64_C(0x9c000)
#define G14V27_SHARED_RO_SIZE UINT64_C(0x8000)
#define G14V27_HANDOFF_MIN UINT64_C(0x648)
#define G14V27_TTBS_MIN UINT64_C(0x400)
#define G14V27_PAGETABLES_MIN UINT64_C(0x40000)
#define G14V27_SHARED_L2_MIN UINT64_C(0x4000)

/* PMGR domain offsets inside G14V27_PMGR_BASE (mapped to window AGXW_G17_WINDOW_GFX1). */
#define G14V27_PMGR_PS_PMP_OFF 0x3d8u
#define G14V27_PMGR_PS_GFX_OFF 0x3f8u
#define G14V27_PMGR_PS_TARGET_MASK 0x0fu
#define G14V27_PMGR_PS_ACTUAL_SHIFT 4u
#define G14V27_PMGR_PS_ACTUAL_MASK 0x0fu
#define G14V27_PMGR_PS_ACTIVE 0x0fu
#define G14V27_PMGR_PS_OFF 0x00u
#define G14V27_PMGR_PS_AUTO_ENABLE (UINT32_C(1) << 28)

/* T8103 SGX ID, Fender & GMMU fault registers (offsets in AGXW_G17_WINDOW_SGX). */
#define G14V27_SGX_FAULT_INFO 0x17030u
#define G14V27_SGX_FAULT_INFO_G14X 0xd8c0u
#define G14V27_SGX_FAULT_ADDR_G14X 0xd8c8u
#define G14V27_SGX_FENDER_STATE 0xd01000u
#define G14V27_SGX_FENDER_STATE_G14X 0xe01000u
#define G14V27_SGX_CORE_MASK_0 0xd01500u
#define G14V27_SGX_CORE_MASK_1 0xd01514u
#define G14V27_SGX_CORE_MASKS_G14X 0xe01500u
#define G14V27_SGX_ID_VERSION 0xd04000u
#define G14V27_SGX_ID_COUNTS_1 0xd04010u
#define G14V27_SGX_ID_CLUSTERS 0xd0401cu
#define G14V27_SGX_ID_UNK18 0xd04018u
#define G14V27_DIE_STRIDE UINT64_C(0x2000000000)

/* T8103 ASC wrapper & mailbox (iop,ascwrap-v4, offsets in AGXW_G17_WINDOW_GFX). */
#define G14V27_ASC_CPU_CONTROL 0x0044u
#define G14V27_ASC_CPU_STATUS 0x0048u
#define G14V27_ASC_CPU_RUN UINT32_C(0x10)
#define G14V27_MBOX_BASE 0x8000u
#define G14V27_MBOX_A2I_CONTROL (G14V27_MBOX_BASE + 0x110u)
#define G14V27_MBOX_I2A_CONTROL (G14V27_MBOX_BASE + 0x114u)
#define G14V27_MBOX_A2I_SEND0 (G14V27_MBOX_BASE + 0x800u)
#define G14V27_MBOX_A2I_SEND1 (G14V27_MBOX_BASE + 0x808u)
#define G14V27_MBOX_I2A_RECV0 (G14V27_MBOX_BASE + 0x830u)
#define G14V27_MBOX_I2A_RECV1 (G14V27_MBOX_BASE + 0x838u)
#define G14V27_MBOX_FULL (UINT32_C(1) << 16)
#define G14V27_MBOX_EMPTY (UINT32_C(1) << 17)

/* RTKit v12 / AGX mailbox protocol constants. */
#define G14V27_EP_MGMT 0x00u
#define G14V27_EP_CRASHLOG 0x01u
#define G14V27_EP_SYSLOG 0x02u
#define G14V27_EP_DEBUG 0x03u
#define G14V27_EP_IOREPORT 0x04u
#define G14V27_EP_OSLOG 0x08u
#define G14V27_EP_FIRMWARE 0x20u
#define G14V27_EP_DOORBELL 0x21u

#define G14V27_MGMT_HELLO 1u
#define G14V27_MGMT_HELLO_REPLY 2u
#define G14V27_MGMT_STARTEP 5u
#define G14V27_MGMT_SET_IOP_PWR 6u
#define G14V27_MGMT_SET_IOP_PWR_ACK 7u
#define G14V27_MGMT_EPMAP 8u
#define G14V27_MGMT_EPMAP_REPLY 8u
#define G14V27_MGMT_SET_AP_PWR 11u
#define G14V27_MGMT_SET_AP_PWR_ACK 11u
#define G14V27_RTKIT_PWR_SLEEP 0x0001u
#define G14V27_RTKIT_PWR_ON 0x0220u
#define G14V27_RTKIT_MIN_VER 11u
#define G14V27_RTKIT_MAX_VER 12u
#define G14V27_RTKIT_BUF_REQUEST 1u

#define G14V27_MSG_INIT (UINT64_C(0x81) << 48)
#define G14V27_INIT_DATA_MASK ((UINT64_C(1) << 44) - 1u)
#define G14V27_MSG_TX_DOORBELL (UINT64_C(0x83) << 48)
#define G14V27_MSG_FWCTL (UINT64_C(0x84) << 48)
#define G14V27_DOORBELL_KICKFW UINT64_C(0x10)
#define G14V27_DOORBELL_DEVCTRL UINT64_C(0x11)
#define G14V27_DEVICE_CONTROL_KICK (G14V27_MSG_FWCTL | G14V27_DOORBELL_DEVCTRL)

/* Priority groups & submission kicks:
 *   Render queues (TA=0, FS=1) use group 0 -> kicks 0x0, 0x1; submit rings 0, 1.
 *   Compute queue (CP=2) uses group 2 -> kick (4*2 + 2) = 0xa; submit ring 3*2 + 2 = 8. */
#define G14V27_DM_TILER 0u
#define G14V27_DM_FRAGMENT 1u
#define G14V27_DM_COMPUTE 2u
#define G14V27_RENDER_GROUP 0u
#define G14V27_COMPUTE_GROUP 2u
#define G14V27_SUBMIT_RING_TA 0u
#define G14V27_SUBMIT_RING_FS 1u
#define G14V27_SUBMIT_RING_CP 8u
#define G14V27_DEVCTL_RING 12u
#define G14V27_EVENT_RING 13u
#define G14V27_LOG_RINGS 14u
#define G14V27_TRACE_RING 15u
#define G14V27_STATS_RING 16u

#define G14V27_KICK_TA (G14V27_MSG_TX_DOORBELL | (UINT64_C(4) * G14V27_RENDER_GROUP + G14V27_DM_TILER))
#define G14V27_KICK_FS (G14V27_MSG_TX_DOORBELL | (UINT64_C(4) * G14V27_RENDER_GROUP + G14V27_DM_FRAGMENT))
#define G14V27_KICK_CP (G14V27_MSG_TX_DOORBELL | (UINT64_C(4) * G14V27_COMPUTE_GROUP + G14V27_DM_COMPUTE))

/* ---- 39/40 UAT geometry & kernel/firmware VA arenas (Linux gpu.rs / mmu.rs) -------- */

#define G14V27_UAT_IAS 39u
#define G14V27_UAT_OAS 40u
#define G14V27_UAT_PAGE_SIZE UINT64_C(0x4000)
#define G14V27_UAT_PAGE_MASK UINT64_C(0x3fff)
#define G14V27_UAT_PHYS_MASK UINT64_C(0x000000ffffffc000)

/* Handoff magic & offsets in gfx-handoff region (Linux mmu.rs struct Handoff). */
#define G14V27_HANDOFF_MAGIC_AP_OFF 0x00u
#define G14V27_HANDOFF_MAGIC_FW_OFF 0x08u
#define G14V27_HANDOFF_LOCK_AP_OFF 0x10u
#define G14V27_HANDOFF_LOCK_FW_OFF 0x11u
#define G14V27_HANDOFF_TURN_OFF 0x14u     /* AtomicU32 */
#define G14V27_HANDOFF_CUR_SLOT_OFF 0x18u /* AtomicU32 */
#define G14V27_HANDOFF_FLUSH_OFF 0x20u    /* FlushInfo[65] */
#define G14V27_HANDOFF_MAGIC_VALUE UINT64_C(0x4b1d000000000003)

/* Upper kernel half VA ranges (39-bit TTBR1: 0xffffff80_0000_0000 .. 0xffffffff_ffff_ffff). */
#define G14V27_IOVA_PRIV_BASE UINT64_C(0xffffffa000000000)
#define G14V27_IOVA_PRIV_END UINT64_C(0xffffffa180000000)
#define G14V27_IOVA_TIMESTAMP_BASE UINT64_C(0xffffffa181400000)
#define G14V27_IOVA_TIMESTAMP_END UINT64_C(0xffffffa185400000)
#define G14V27_IOVA_SHARED_BASE UINT64_C(0xffffffa800000000)
#define G14V27_IOVA_SHARED_END UINT64_C(0xffffffaa00000000)
#define G14V27_IOVA_SHARED_RO_BASE UINT64_C(0xffffffaa00000000)
#define G14V27_IOVA_SHARED_RO_END UINT64_C(0xffffffac00000000)
#define G14V27_IOVA_GPU_BASE UINT64_C(0xffffffac00000000)
#define G14V27_IOVA_GPU_END UINT64_C(0xffffffae00000000)
#define G14V27_IOVA_BUFMGR_HIGH UINT64_C(0xffffffaeffff0000)
#define G14V27_IOVA_MMIO_BASE UINT64_C(0xffffffaf00000000)
#define G14V27_IOVA_MMIO_END UINT64_C(0xffffffb000000000)

/* Context 0 lower half VAs (TTBR0 of context 0). */
#define G14V27_IOVA_BUFMGR_LOW UINT64_C(0x2000000000)
#define G14V27_IOVA_BOOT_CLIENT UINT64_C(0x2000100000)
#define G14V27_DEFAULT_USC_BASE UINT64_C(0x1100000000)

/* UAT PTE protection classes (Linux pgtable.rs mod prot):
 *   attr_idx: 0=CACHED, 1=DEV, 2=UNCACHED
 *   ap: 0=FW_GPU, 1=FW, 2=GPU
 *   UXN/PXN/GPU_ACCESS:
 *     PROT_FW_PRIV_RW:        ap=1, pxn=0, uxn=1, attr=0 (cached)
 *     PROT_FW_SHARED_RW:      ap=1, pxn=0, uxn=1, attr=2 (uncached)
 *     PROT_FW_SHARED_RO:      ap=1, pxn=0, uxn=0, attr=2 (uncached)
 *     PROT_GPU_FW_SHARED_RW:  ap=0, pxn=1, uxn=1, attr=2 (uncached)
 *     PROT_GPU_SHARED_RW:     ap=2, pxn=0, uxn=1, attr=2 (uncached)
 *     PROT_FW_MMIO_RW:        ap=1, pxn=0, uxn=1, attr=1 (dev)
 *     PROT_FW_MMIO_RO:        ap=1, pxn=0, uxn=0, attr=1 (dev) */
#define G14V27_PROT_FW_PRIV_RW 0u
#define G14V27_PROT_FW_SHARED_RW 1u
#define G14V27_PROT_FW_SHARED_RO 2u
#define G14V27_PROT_GPU_FW_SHARED_RW 3u
#define G14V27_PROT_GPU_SHARED_RW 4u
#define G14V27_PROT_FW_MMIO_RW 5u
#define G14V27_PROT_FW_MMIO_RO 6u

/* ---- LAYOUT_G14G / LAYOUT_G14X sizes & offsets ------------------------------------- */

#define G14V27_FIRMWARE_WORD UINT64_C(0x0c8a8342839204c8)
#define G14V27_FIRMWARE_WORD_G14X UINT64_C(0x0c8a836f049404b8)
#define G14V27_FIRMWARE_WORD_27_3 UINT64_C(0x0c8a8342839604c8)
#define G14V27_FIRMWARE_WORD_G14X_27_3 UINT64_C(0x0c8a836f049a04b8)
#define G14V27_INITDATA_BYTES 0xc8u
#define G14V27_DIRECTORY_BYTES 0x4c8u
#define G14V27_DIRECTORY_BYTES_G14X 0x4b8u
#define G14V27_HARDWARE_BYTES 0x2788u
#define G14V27_HARDWARE_BYTES_G14X 0x2790u
#define G14V27_CONTROLLER_BYTES 0x6c48u
#define G14V27_CONTROLLER_BYTES_G14X 0x9c68u
#define G14V27_GLOBALS_BYTES 0xe48u
#define G14V27_GLOBALS_BYTES_G14X 0x1250u
#define G14V27_CONTROL_BYTES 0xe850u
#define G14V27_CONTROL_BYTES_G14X 0xede0u
#define G14V27_POWER_BYTES 0x6a0u
#define G14V27_IDS_BYTES 0x134cu
#define G14V27_IDS_BYTES_G14X 0x1800u
#define G14V27_STATUS_BYTES 0x20u
#define G14V27_EXTRA_BYTES 0x88u /* 0x80 child + 8-byte temp gen at +0x80 */
#define G14V27_COREDUMP_COPY_BYTES 0x8000u

/* Directory record sizes (LAYOUT_G14G vs LAYOUT_G14X) */
#define G14V27_REC0_OFF 0x10u
#define G14V27_REC0_BYTES 0x88u
#define G14V27_REC_TA_OFF 0x254u
#define G14V27_REC_TA_BYTES 0x678u
#define G14V27_REC_TA_BYTES_G14X 0xc18u
#define G14V27_REC_FS_OFF 0x25cu
#define G14V27_REC_FS_BYTES 0x760u
#define G14V27_REC_FS_BYTES_G14X 0x1248u
#define G14V27_REC_CP_OFF 0x264u
#define G14V27_REC_CP_BYTES 0x6d0u
#define G14V27_REC_CP_BYTES_G14X 0xe10u
#define G14V27_REC_RECOV_OFF 0x26cu
#define G14V27_REC_RECOV_BYTES 0x60u
#define G14V27_DIR_MARKER_OFF 0x3e4u
#define G14V27_DIR_MARKER_OFF_G14X 0x3d4u
#define G14V27_DIR_CONTROLLER_OFF 0x485u
#define G14V27_DIR_CONTROLLER_OFF_G14X 0x475u

/* Control record offsets (LAYOUT_G14G vs LAYOUT_G14X) */
#define G14V27_CTL_RECOVERY_SNAPSHOT 0x4298u
#define G14V27_CTL_RECOVERY_SNAPSHOT_ENTRIES 273u
#define G14V27_CTL_FLUSH_RING 0x4be0u
#define G14V27_CTL_FLUSH_RING_G14X 0x5168u
#define G14V27_CTL_RECOVERY_GEN 0x4bf0u
#define G14V27_CTL_RECOVERY_GEN_G14X 0x5180u
#define G14V27_CTL_RECOVERY_PHASE 0x4c00u
#define G14V27_CTL_RECOVERY_PHASE_G14X 0x5190u
#define G14V27_CTL_INSTALL_REQ 0x4c24u
#define G14V27_CTL_INSTALL_REQ_G14X 0x51b4u
#define G14V27_CTL_IDLE_ACK 0xe838u
#define G14V27_CTL_IDLE_ACK_G14X 0xedc8u

/* Globals offsets (LAYOUT_G14G vs LAYOUT_G14X) */
#define G14V27_GLB_IDLE_GEN 0xe40u
#define G14V27_GLB_IDLE_GEN_G14X 0x124cu

/* Hardware auxiliary OPP tables (T602x CS & AFR) and SRAM ptr */
#define G14V27_HW_SRAM_PTR_OFF 0xfa0u
#define G14V27_HW_AUX_PSTATES_CS_OFF 0x1b64u
#define G14V27_HW_AUX_PSTATES_AFR_OFF 0x1cacu

/* Channel geometry (m3_init_26.rs & m3_channel_format.rs) */
#define G14V27_CHANNEL_COUNT 34u
#define G14V27_RING_RECORDS 256u
#define G14V27_TRACE_RECORDS 512u
#define G14V27_SUBMISSION_BYTES 0x18u
#define G14V27_CONTROL_MSG_BYTES 0x40u
#define G14V27_RX_MSG_BYTES 0x48u
#define G14V27_LOG_THREADS 9u
#define G14V27_LOG_PAYLOAD_BYTES 0xd8u

/* Queue geometry (v27_2.rs) */
#define G14V27_QUEUE_BYTES 0x2cc0u
#define G14V27_POSITIONS_BYTES 0x2860u
#define G14V27_POINTERS_BYTES 0x2860u
#define G14V27_SCHEDULER_BYTES 0x40u
#define G14V27_QSTAMPS_BYTES 0x18u
#define G14V27_QUEUE_CAPACITY 0x500u
#define G14V27_QUEUE_RECORDS_OFF 0x90u
#define G14V27_QUEUE_RECORD_BYTES 0x58u
#define G14V27_QUEUE_SCHEDULER_OFF 0x7cu
#define G14V27_QUEUE_SCHEDULER_OFF_G14X 0x78u
#define G14V27_SCHEDULER_MARKER_OFF 0x27u
#define G14V27_SCHEDULER_MARKER_OFF_G14X 0x33u

/* Command pool geometry (v27_2.rs) */
#define G14V27_POOL_SLOTS 48u
#define G14V27_CMD_STRIDE 0x1000u
#define G14V27_STREAM_STRIDE 0x400u
#define G14V27_TRACKING_STRIDE 0x100u
#define G14V27_CURSOR_STRIDE 0x40u
#define G14V27_EVENT_STAMP_STRIDE 0x40u
#define G14V27_STAMP_STRIDE 0x80u
#define G14V27_STAMP_STEP 0x100u
#define G14V27_RENDER_STAMP_PAIR 0x10u

/* T8103 hardware preemption buffer sizes (hw/t8103.rs) */
#define G14V27_PREEMPT1_SIZE 0x540u
#define G14V27_PREEMPT2_SIZE 0x280u
#define G14V27_PREEMPT3_SIZE 0x20u
#define G14V27_COMPUTE_PREEMPT1_SIZE 0x7f80u
#define G14V27_TILING_CONTROL UINT32_C(0xa041)

/* ---- T8103 27.2 Register Table (hw/t8103.rs) --------------------------------------- */

#define G14V27_IO_TABLE_OFF 0x640u
#define G14V27_IO_RECORD_BYTES 40u
#define G14V27_IO_SLOTS 60u

/* WRITABLE_V27_2 bitmask for T8103 (slots 0,2,3,5..8,12,17,25..27,31..40,42..48,52..55,58) */
#define G14V27_T8103_WRITABLE_MASK                                                                 \
    ((UINT64_C(1) << 0) | (UINT64_C(1) << 2) | (UINT64_C(1) << 3) | (UINT64_C(1) << 5) |          \
     (UINT64_C(1) << 6) | (UINT64_C(1) << 7) | (UINT64_C(1) << 8) | (UINT64_C(1) << 12) |         \
     (UINT64_C(1) << 17) | (UINT64_C(1) << 25) | (UINT64_C(1) << 26) | (UINT64_C(1) << 27) |      \
     (UINT64_C(1) << 31) | (UINT64_C(1) << 32) | (UINT64_C(1) << 33) | (UINT64_C(1) << 34) |      \
     (UINT64_C(1) << 35) | (UINT64_C(1) << 36) | (UINT64_C(1) << 37) | (UINT64_C(1) << 38) |      \
     (UINT64_C(1) << 39) | (UINT64_C(1) << 40) | (UINT64_C(1) << 42) | (UINT64_C(1) << 43) |      \
     (UINT64_C(1) << 44) | (UINT64_C(1) << 45) | (UINT64_C(1) << 46) | (UINT64_C(1) << 47) |      \
     (UINT64_C(1) << 48) | (UINT64_C(1) << 52) | (UINT64_C(1) << 53) | (UINT64_C(1) << 54) |      \
     (UINT64_C(1) << 55) | (UINT64_C(1) << 58))
/* T8112 / T6000 / T6001 add slot 9 (push telemetry dashboard). */
#define G14V27_T8112_WRITABLE_MASK (G14V27_T8103_WRITABLE_MASK | (UINT64_C(1) << 9))
#define G14V27_T600X_WRITABLE_MASK G14V27_T8112_WRITABLE_MASK
/* T6002 adds slot 13 (ANE1 doorbell). */
#define G14V27_T6002_WRITABLE_MASK (G14V27_T600X_WRITABLE_MASK | (UINT64_C(1) << 13))
/* T6020 / T6021 add slots 11 (push telemetry cfg) & 18 (AFR clkgen); T6022 adds slot 13. */
#define G14V27_T602X_WRITABLE_MASK                                                                 \
    (G14V27_T8112_WRITABLE_MASK | (UINT64_C(1) << 11) | (UINT64_C(1) << 18))
#define G14V27_T6022_WRITABLE_MASK (G14V27_T602X_WRITABLE_MASK | (UINT64_C(1) << 13))

/* GpuCore enum values (Linux hw/mod.rs). */
#define G14V27_GPU_CORE_G13G 11u
#define G14V27_GPU_CORE_G13S 12u
#define G14V27_GPU_CORE_G13C 13u
#define G14V27_GPU_CORE_G14G 15u
#define G14V27_GPU_CORE_G14S 16u
#define G14V27_GPU_CORE_G14C 17u
#define G14V27_GPU_CORE_G14D 18u

struct agxw_g14v27_reg_entry {
    uint32_t slot;
    uint32_t is_sgx;
    uint64_t base_or_off;
    uint32_t size;
    uint32_t install;
    uint64_t relative;
    uint64_t install_va_off; /* 0 = bump allocator, nonzero = fixed offset in IOVA_MMIO */
    uint64_t die_stride;     /* 0 = single die, G14V27_DIE_STRIDE = dual-die contiguous */
};

static const struct agxw_g14v27_reg_entry g14v27_t8103_registers[14] = {
    {0u,  0u, UINT64_C(0x23b104000), 0x4000u,  0u, UINT64_C(0),        0u, 0u},
    {1u,  0u, UINT64_C(0x23b2e8000), 0x1000u,  1u, UINT64_C(0),        0u, 0u},
    {2u,  0u, UINT64_C(0x23bc00000), 0x1000u,  1u, UINT64_C(0),        0u, 0u},
    {3u,  0u, UINT64_C(0x200004000), 0x50000u, 0u, UINT64_C(0),        0u, 0u},
    {5u,  0u, UINT64_C(0x23b738000), 0x1000u,  1u, UINT64_C(0),        0u, 0u},
    {12u, 0u, UINT64_C(0x26b45c000), 0x4000u,  0u, UINT64_C(0),        0u, 0u},
    {17u, 1u, UINT64_C(0x0),         0x20000u, 1u, UINT64_C(0),        0u, 0u},
    {31u, 1u, UINT64_C(0xd04000),    0xc000u,  1u, UINT64_C(0xd04000), 0u, 0u},
    {32u, 1u, UINT64_C(0xd61000),    0x1000u,  1u, UINT64_C(0xd61000), 0u, 0u},
    {34u, 1u, UINT64_C(0xd10000),    0x4000u,  1u, UINT64_C(0xd10000), 0u, 0u},
    {37u, 1u, UINT64_C(0xe10000),    0x1000u,  1u, UINT64_C(0xe10000), 0u, 0u},
    {38u, 1u, UINT64_C(0xd18000),    0x4000u,  1u, UINT64_C(0xd18000), 0u, 0u},
    {40u, 1u, UINT64_C(0xd00000),    0x4000u,  1u, UINT64_C(0xd00000), 0u, 0u},
    {44u, 1u, UINT64_C(0xd80000),    0x5000u,  1u, UINT64_C(0),        0u, 0u},
};

/* T8112 (M2, G14G) register table (Linux hw/t8112.rs REGISTERS_V27_2). */
static const struct agxw_g14v27_reg_entry g14v27_t8112_registers[15] = {
    {0u,  0u, UINT64_C(0x23b0c4000), 0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {1u,  0u, UINT64_C(0x23b2c0000), 0x1000u,  1u, UINT64_C(0),        0u,                0u},
    {3u,  0u, UINT64_C(0x200f04000), 0x18000u, 0u, UINT64_C(0),        0u,                0u},
    {8u,  0u, UINT64_C(0x27d050000), 0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {9u,  0u, UINT64_C(0x23b3d0000), 0x1000u,  1u, UINT64_C(0),        UINT64_C(0x100000), 0u},
    {10u, 0u, UINT64_C(0x23b3c0000), 0x1000u,  1u, UINT64_C(0),        0u,                0u},
    {12u, 0u, UINT64_C(0x26b45c000), 0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {17u, 1u, UINT64_C(0x0),         0x20000u, 1u, UINT64_C(0),        0u,                0u},
    {31u, 1u, UINT64_C(0xd04000),    0xc000u,  1u, UINT64_C(0xd04000), 0u,                0u},
    {32u, 1u, UINT64_C(0xd61000),    0x1000u,  1u, UINT64_C(0xd61000), 0u,                0u},
    {33u, 1u, UINT64_C(0xe0c000),    0x4000u,  1u, UINT64_C(0xe0c000), 0u,                0u},
    {34u, 1u, UINT64_C(0xd10000),    0x4000u,  1u, UINT64_C(0xd10000), 0u,                0u},
    {37u, 1u, UINT64_C(0xe10000),    0x1000u,  1u, UINT64_C(0xe10000), 0u,                0u},
    {40u, 1u, UINT64_C(0xd00000),    0x4000u,  1u, UINT64_C(0xd00000), 0u,                0u},
    {44u, 1u, UINT64_C(0xd80000),    0x8000u,  1u, UINT64_C(0),        0u,                0u},
};

/* T6000 (M1 Pro, G13S) register table (Linux hw/t600x.rs REGISTERS_V27_2_T6000). */
static const struct agxw_g14v27_reg_entry g14v27_t6000_registers[15] = {
    {0u,  0u, UINT64_C(0x28e104000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {1u,  0u, UINT64_C(0x28e488000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {3u,  0u, UINT64_C(0x200004000), 0x14000u, 0u, UINT64_C(0),        0u,                0u},
    {6u,  0u, UINT64_C(0x2643c4000), 0x1000u,  1u, UINT64_C(0),        0u,                0u},
    {9u,  0u, UINT64_C(0x28e3d0000), 0x1000u,  1u, UINT64_C(0),        UINT64_C(0x100000), 0u},
    {10u, 0u, UINT64_C(0x28e3c0000), 0x2000u,  1u, UINT64_C(0),        0u,                0u},
    {12u, 0u, UINT64_C(0x28545c000), 0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {17u, 1u, UINT64_C(0x0),         0x20000u, 1u, UINT64_C(0),        0u,                0u},
    {31u, 1u, UINT64_C(0xd04000),    0xc000u,  1u, UINT64_C(0xd04000), 0u,                0u},
    {32u, 1u, UINT64_C(0xd61000),    0x1000u,  1u, UINT64_C(0xd61000), 0u,                0u},
    {34u, 1u, UINT64_C(0xd10000),    0x4000u,  1u, UINT64_C(0xd10000), 0u,                0u},
    {37u, 1u, UINT64_C(0xe10000),    0x1000u,  1u, UINT64_C(0xe10000), 0u,                0u},
    {38u, 1u, UINT64_C(0xd18000),    0x4000u,  1u, UINT64_C(0xd18000), 0u,                0u},
    {40u, 1u, UINT64_C(0xd00000),    0x4000u,  1u, UINT64_C(0xd00000), 0u,                0u},
    {44u, 1u, UINT64_C(0xd80000),    0x8000u,  1u, UINT64_C(0),        0u,                0u},
};

/* T6001 (M1 Max, G13C) register table (Linux hw/t600x.rs REGISTERS_V27_2_T6001). */
static const struct agxw_g14v27_reg_entry g14v27_t6001_registers[15] = {
    {0u,  0u, UINT64_C(0x28e104000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {1u,  0u, UINT64_C(0x28e494000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {3u,  0u, UINT64_C(0x200004000), 0x14000u, 0u, UINT64_C(0),        0u,                0u},
    {6u,  0u, UINT64_C(0x2643c4000), 0x1000u,  1u, UINT64_C(0),        0u,                0u},
    {9u,  0u, UINT64_C(0x28e3d0000), 0x1000u,  1u, UINT64_C(0),        UINT64_C(0x100000), 0u},
    {10u, 0u, UINT64_C(0x28e3c0000), 0x2000u,  1u, UINT64_C(0),        0u,                0u},
    {12u, 0u, UINT64_C(0x28545c000), 0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {17u, 1u, UINT64_C(0x0),         0x20000u, 1u, UINT64_C(0),        0u,                0u},
    {31u, 1u, UINT64_C(0xd04000),    0xc000u,  1u, UINT64_C(0xd04000), 0u,                0u},
    {32u, 1u, UINT64_C(0xd61000),    0x1000u,  1u, UINT64_C(0xd61000), 0u,                0u},
    {34u, 1u, UINT64_C(0xd10000),    0x4000u,  1u, UINT64_C(0xd10000), 0u,                0u},
    {37u, 1u, UINT64_C(0xe10000),    0x1000u,  1u, UINT64_C(0xe10000), 0u,                0u},
    {38u, 1u, UINT64_C(0xd18000),    0x4000u,  1u, UINT64_C(0xd18000), 0u,                0u},
    {40u, 1u, UINT64_C(0xd00000),    0x4000u,  1u, UINT64_C(0xd00000), 0u,                0u},
    {44u, 1u, UINT64_C(0xd80000),    0x8000u,  1u, UINT64_C(0),        0u,                0u},
};

/* T6002 (M1 Ultra, G13D) dual-die register table (Linux hw/t600x.rs REGISTERS_V27_2_T6002). */
static const struct agxw_g14v27_reg_entry g14v27_t6002_registers[17] = {
    {0u,  0u, UINT64_C(0x28e104000),  0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {1u,  0u, UINT64_C(0x28e494000),  0x4000u,  1u, UINT64_C(0),        0u,                G14V27_DIE_STRIDE},
    {3u,  0u, UINT64_C(0x200004000),  0x14000u, 0u, UINT64_C(0),        0u,                0u},
    {6u,  0u, UINT64_C(0x2643c4000),  0x1000u,  1u, UINT64_C(0),        0u,                0u},
    {7u,  0u, UINT64_C(0x22643c4000), 0x1000u,  1u, UINT64_C(0),        0u,                0u},
    {9u,  0u, UINT64_C(0x28e3d0000),  0x1000u,  1u, UINT64_C(0),        UINT64_C(0x100000), 0u},
    {10u, 0u, UINT64_C(0x28e3c0000),  0x2000u,  1u, UINT64_C(0),        0u,                0u},
    {12u, 0u, UINT64_C(0x28545c000),  0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {13u, 0u, UINT64_C(0x228545c000), 0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {17u, 1u, UINT64_C(0x0),          0x20000u, 1u, UINT64_C(0),        0u,                0u},
    {31u, 1u, UINT64_C(0xd04000),     0xc000u,  1u, UINT64_C(0xd04000), 0u,                0u},
    {32u, 1u, UINT64_C(0xd61000),     0x1000u,  1u, UINT64_C(0xd61000), 0u,                0u},
    {34u, 1u, UINT64_C(0xd10000),     0x4000u,  1u, UINT64_C(0xd10000), 0u,                0u},
    {37u, 1u, UINT64_C(0xe10000),     0x1000u,  1u, UINT64_C(0xe10000), 0u,                0u},
    {38u, 1u, UINT64_C(0xd18000),     0x4000u,  1u, UINT64_C(0xd18000), 0u,                0u},
    {40u, 1u, UINT64_C(0xd00000),     0x4000u,  1u, UINT64_C(0xd00000), 0u,                0u},
    {44u, 1u, UINT64_C(0xd80000),     0x8000u,  1u, UINT64_C(0),        0u,                0u},
};

/* T6020 / T6021 / T6022 (M2 Pro/Max/Ultra, G14S/C/D) register tables (Linux hw/t602x.rs). */
static const struct agxw_g14v27_reg_entry g14v27_t6020_registers[20] = {
    {0u,  0u, UINT64_C(0x28e106000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {1u,  0u, UINT64_C(0x28e460000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {3u,  0u, UINT64_C(0x2001c4000), 0x18000u, 0u, UINT64_C(0),        0u,                0u},
    {4u,  0u, UINT64_C(0x28e118000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {9u,  0u, UINT64_C(0x28e3d0000), 0x4000u,  1u, UINT64_C(0),        UINT64_C(0x100000), 0u},
    {10u, 0u, UINT64_C(0x28e3c0000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {11u, 0u, UINT64_C(0x28e3d8000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {12u, 0u, UINT64_C(0x28545c000), 0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {17u, 1u, UINT64_C(0x0),         0x20000u, 1u, UINT64_C(0),        0u,                0u},
    {18u, 1u, UINT64_C(0xeac000),    0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {31u, 1u, UINT64_C(0xd04000),    0x8000u,  1u, UINT64_C(0xd04000), 0u,                0u},
    {33u, 1u, UINT64_C(0xd50000),    0x4000u,  1u, UINT64_C(0xd50000), 0u,                0u},
    {34u, 1u, UINT64_C(0xd10000),    0x4000u,  1u, UINT64_C(0xd10000), 0u,                0u},
    {36u, 1u, UINT64_C(0xd40000),    0x4000u,  1u, UINT64_C(0xd40000), 0u,                0u},
    {37u, 1u, UINT64_C(0xd60000),    0x20000u, 1u, UINT64_C(0xd60000), 0u,                0u},
    {38u, 1u, UINT64_C(0xd44000),    0x4000u,  1u, UINT64_C(0xd44000), 0u,                0u},
    {39u, 1u, UINT64_C(0xd4c000),    0x200u,   1u, UINT64_C(0xd4c000), 0u,                0u},
    {40u, 1u, UINT64_C(0xe40000),    0x4000u,  1u, UINT64_C(0xe40000), 0u,                0u},
    {42u, 1u, UINT64_C(0xe00000),    0x4000u,  1u, UINT64_C(0xe00000), 0u,                0u},
    {44u, 1u, UINT64_C(0xe08000),    0x8000u,  1u, UINT64_C(0),        0u,                0u},
};

static const struct agxw_g14v27_reg_entry g14v27_t6021_registers[20] = {
    {0u,  0u, UINT64_C(0x28e106000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {1u,  0u, UINT64_C(0x28e478000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {3u,  0u, UINT64_C(0x2001c4000), 0x18000u, 0u, UINT64_C(0),        0u,                0u},
    {4u,  0u, UINT64_C(0x28e118000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {9u,  0u, UINT64_C(0x28e3d0000), 0x4000u,  1u, UINT64_C(0),        UINT64_C(0x100000), 0u},
    {10u, 0u, UINT64_C(0x28e3c0000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {11u, 0u, UINT64_C(0x28e3d8000), 0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {12u, 0u, UINT64_C(0x28545c000), 0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {17u, 1u, UINT64_C(0x0),         0x20000u, 1u, UINT64_C(0),        0u,                0u},
    {18u, 1u, UINT64_C(0xeac000),    0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {31u, 1u, UINT64_C(0xd04000),    0x8000u,  1u, UINT64_C(0xd04000), 0u,                0u},
    {33u, 1u, UINT64_C(0xd50000),    0x4000u,  1u, UINT64_C(0xd50000), 0u,                0u},
    {34u, 1u, UINT64_C(0xd10000),    0x4000u,  1u, UINT64_C(0xd10000), 0u,                0u},
    {36u, 1u, UINT64_C(0xd40000),    0x4000u,  1u, UINT64_C(0xd40000), 0u,                0u},
    {37u, 1u, UINT64_C(0xd60000),    0x20000u, 1u, UINT64_C(0xd60000), 0u,                0u},
    {38u, 1u, UINT64_C(0xd44000),    0x4000u,  1u, UINT64_C(0xd44000), 0u,                0u},
    {39u, 1u, UINT64_C(0xd4c000),    0x200u,   1u, UINT64_C(0xd4c000), 0u,                0u},
    {40u, 1u, UINT64_C(0xe40000),    0x4000u,  1u, UINT64_C(0xe40000), 0u,                0u},
    {42u, 1u, UINT64_C(0xe00000),    0x4000u,  1u, UINT64_C(0xe00000), 0u,                0u},
    {44u, 1u, UINT64_C(0xe08000),    0x8000u,  1u, UINT64_C(0),        0u,                0u},
};

static const struct agxw_g14v27_reg_entry g14v27_t6022_registers[21] = {
    {0u,  0u, UINT64_C(0x28e106000),  0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {1u,  0u, UINT64_C(0x28e478000),  0x4000u,  1u, UINT64_C(0),        0u,                G14V27_DIE_STRIDE},
    {3u,  0u, UINT64_C(0x2001c4000),  0x18000u, 0u, UINT64_C(0),        0u,                0u},
    {4u,  0u, UINT64_C(0x28e118000),  0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {9u,  0u, UINT64_C(0x28e3d0000),  0x4000u,  1u, UINT64_C(0),        UINT64_C(0x100000), 0u},
    {10u, 0u, UINT64_C(0x28e3c0000),  0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {11u, 0u, UINT64_C(0x28e3d8000),  0x4000u,  1u, UINT64_C(0),        0u,                0u},
    {12u, 0u, UINT64_C(0x28545c000),  0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {13u, 0u, UINT64_C(0x228545c000), 0x4000u,  0u, UINT64_C(0),        0u,                0u},
    {17u, 1u, UINT64_C(0x0),          0x20000u, 1u, UINT64_C(0),        0u,                0u},
    {18u, 1u, UINT64_C(0xeac000),     0x4000u,  1u, UINT64_C(0),        0u,                G14V27_DIE_STRIDE},
    {31u, 1u, UINT64_C(0xd04000),     0x8000u,  1u, UINT64_C(0xd04000), 0u,                0u},
    {33u, 1u, UINT64_C(0xd50000),     0x4000u,  1u, UINT64_C(0xd50000), 0u,                0u},
    {34u, 1u, UINT64_C(0xd10000),     0x4000u,  1u, UINT64_C(0xd10000), 0u,                0u},
    {36u, 1u, UINT64_C(0xd40000),     0x4000u,  1u, UINT64_C(0xd40000), 0u,                0u},
    {37u, 1u, UINT64_C(0xd60000),     0x20000u, 1u, UINT64_C(0xd60000), 0u,                0u},
    {38u, 1u, UINT64_C(0xd44000),     0x4000u,  1u, UINT64_C(0xd44000), 0u,                0u},
    {39u, 1u, UINT64_C(0xd4c000),     0x200u,   1u, UINT64_C(0xd4c000), 0u,                0u},
    {40u, 1u, UINT64_C(0xe40000),     0x4000u,  1u, UINT64_C(0xe40000), 0u,                0u},
    {42u, 1u, UINT64_C(0xe00000),     0x4000u,  1u, UINT64_C(0xe00000), 0u,                0u},
    {44u, 1u, UINT64_C(0xe08000),     0x8000u,  1u, UINT64_C(0),        0u,                0u},
};

/* Per-SoC hardware configuration for G13/G14 v27.2 backend (T8103/T8112/T600x/T602x). */
struct agxw_g14v27_chip_spec {
    uint32_t chip_id;
    uint32_t hw_family;      /* ID_VERSION[31:24]: 4=G13, 5=G14G, 6=G14X */
    uint32_t hw_variant;     /* ID_VERSION[23:16]: 2='G', 3='S', 4='C'/'D' */
    uint32_t gpu_core;       /* G14V27_GPU_CORE_* */
    uint32_t uat_oas;        /* 40 (T8103/T8112) or 42 (T600x/T602x) */
    uint32_t num_dies;       /* 1 or 2 */
    uint32_t max_clusters;   /* 1, 2, 4, or 8 */
    uint32_t max_cores;      /* 8 (G13) or 10 (G14) */
    uint32_t tiling_control; /* 0xa041, 0xa540, or 0x180340 */
    uint32_t compute_preempt1_size;
    uint32_t max_freq_mhz;
    uint32_t is_g14x;        /* 0 = LAYOUT_G14G, 1 = LAYOUT_G14X */
    uint32_t db_unk_454;
    uint32_t reg_count;
    uint64_t sgx_base;
    uint64_t writable_mask;
    uint64_t active_mccs;    /* written at HwDataB +0x10a8 (u64) */
    uint64_t fast_sensor_mask[2];
    uint64_t fast_sensor_mask_alt[2];
    uint64_t sram_offset;    /* 0 = none; 0xd60000 on LAYOUT_G14X */
    uint32_t sram_size;      /* 0 = none; 0x20000 on LAYOUT_G14X */
    uint32_t pad0;
    const struct agxw_g14v27_reg_entry *regs;
};

static inline uint64_t agxw_g14v27_pa_mask(uint32_t uat_oas)
{
    return ((UINT64_C(1) << uat_oas) - 1u) & ~G14V27_UAT_PAGE_MASK;
}

static inline const struct agxw_g14v27_chip_spec *agxw_g14v27_chip_lookup(uint32_t chip_id)
{
    static const struct agxw_g14v27_chip_spec specs[8] = {
        {
            0x8103u, 4u, 2u, G14V27_GPU_CORE_G13G, 40u, 1u, 1u, 8u,
            0xa041u, 0x7f80u, 1278u, 0u, 1u, 14u,
            UINT64_C(0x204000000), G14V27_T8103_WRITABLE_MASK, UINT64_C(1),
            {UINT64_C(0x12), 0u}, {UINT64_C(0x12), 0u}, 0u, 0u, 0u,
            g14v27_t8103_registers
        },
        {
            0x8112u, 5u, 2u, G14V27_GPU_CORE_G14G, 40u, 1u, 1u, 10u,
            0xa041u, 0x10000u, 1398u, 0u, 1u, 15u,
            UINT64_C(0x204000000), G14V27_T8112_WRITABLE_MASK, UINT64_C(1),
            {UINT64_C(0x6800), 0u}, {UINT64_C(0x6800), 0u}, 0u, 0u, 0u,
            g14v27_t8112_registers
        },
        {
            0x6000u, 4u, 3u, G14V27_GPU_CORE_G13S, 42u, 1u, 2u, 8u,
            0xa540u, 0x3bd00u, 1296u, 0u, 1u, 15u,
            UINT64_C(0x404000000), G14V27_T600X_WRITABLE_MASK, UINT64_C(0xf),
            {UINT64_C(0x8080), 0u}, {UINT64_C(0x9090), 0u}, 0u, 0u, 0u,
            g14v27_t6000_registers
        },
        {
            0x6001u, 4u, 4u, G14V27_GPU_CORE_G13C, 42u, 1u, 4u, 8u,
            0xa540u, 0x3bd00u, 1296u, 0u, 1u, 15u,
            UINT64_C(0x404000000), G14V27_T600X_WRITABLE_MASK, UINT64_C(0xff),
            {UINT64_C(0x80808080), 0u}, {UINT64_C(0x90909090), 0u}, 0u, 0u, 0u,
            g14v27_t6001_registers
        },
        {
            0x6002u, 4u, 4u, G14V27_GPU_CORE_G13C, 42u, 2u, 8u, 8u,
            0xa540u, 0x3bd00u, 1296u, 0u, 1u, 17u,
            UINT64_C(0x404000000), G14V27_T6002_WRITABLE_MASK, UINT64_C(0xffff),
            {UINT64_C(0x8080808080808080), 0u}, {UINT64_C(0x9090909090909090), 0u}, 0u, 0u, 0u,
            g14v27_t6002_registers
        },
        {
            0x6020u, 6u, 3u, G14V27_GPU_CORE_G14S, 42u, 1u, 2u, 10u,
            0x180340u, 0x25980u, 1398u, 1u, 0u, 20u,
            UINT64_C(0x404000000), G14V27_T602X_WRITABLE_MASK, UINT64_C(0xf),
            {UINT64_C(0xc000d00), 0u}, {UINT64_C(0x1d001d00), 0u},
            UINT64_C(0xd60000), 0x20000u, 0u,
            g14v27_t6020_registers
        },
        {
            0x6021u, 6u, 4u, G14V27_GPU_CORE_G14C, 42u, 1u, 4u, 10u,
            0x180340u, 0x25980u, 1398u, 1u, 1u, 20u,
            UINT64_C(0x404000000), G14V27_T602X_WRITABLE_MASK, UINT64_C(0xff),
            {UINT64_C(0x40005000c000d00), 0u}, {UINT64_C(0x140015001d001d00), 0u},
            UINT64_C(0xd60000), 0x20000u, 0u,
            g14v27_t6021_registers
        },
        {
            0x6022u, 6u, 4u, G14V27_GPU_CORE_G14D, 42u, 2u, 8u, 10u,
            0x180340u, 0x4b300u, 1398u, 1u, 1u, 21u,
            UINT64_C(0x404000000), G14V27_T6022_WRITABLE_MASK, UINT64_C(0xffff),
            {UINT64_C(0x40005000c000d00), UINT64_C(0xd000c0005000400)},
            {UINT64_C(0x140015001d001d00), UINT64_C(0x1d001c0015001400)},
            UINT64_C(0xd60000), 0x20000u, 0u,
            g14v27_t6022_registers
        },
    };
    uint32_t want = (chip_id == 0u) ? 0x8103u : chip_id;
    for (uint32_t i = 0u; i < 8u; i++)
    {
        if (specs[i].chip_id == want)
            return &specs[i];
    }
    return &specs[0];
}

/* ---- Hardware block & OPP offsets (COMMON26_HW_PERF_*) ----------------------------- */

#define G14V27_HW_COREDUMP_SIZE_OFF 0xfa8u
#define G14V27_HW_CHIP_ID_OFF 0xfb0u
#define G14V27_HW_UAT_TTB_BASE_OFF 0x10ccu
#define G14V27_HW_GPU_CORE_ID_OFF 0x10d4u
#define G14V27_HW_GPU_REV_ID_OFF 0x10d8u
#define G14V27_HW_NUM_CORES_OFF 0x10dcu
#define G14V27_HW_MAX_PSTATE_OFF 0x10e0u
#define G14V27_HW_PERF_FREQ_OFF 0x10e4u
#define G14V27_HW_PERF_CORE_VOLT_OFF 0x1124u
#define G14V27_HW_PERF_SRAM_VOLT_OFF 0x1524u
#define G14V27_HW_PERF_ROW_STRIDE 0x40u
#define G14V27_HW_PERF_ROWS 16u
#define G14V27_HW_PERF_LANES 16u
#define G14V27_HW_PERF_SCALE_OFF 0x1964u
#define G14V27_HW_PERF_REL_A_OFF 0x19e4u
#define G14V27_HW_PERF_REL_B_OFF 0x1a24u
#define G14V27_HW_PERF_INDEX_MAP_OFF 0x1ae4u

/* G14V27_GPU_CORE_G13G..G14D defined above. */

/* T8103 OPPs (t8103.dtsi): 7 states (0..6), base=1 (396 MHz), top=6 (1278 MHz) */
#define G14V27_T8103_OPP_COUNT 7u
#define G14V27_T8103_BASE_PSTATE 1u
#define G14V27_T8103_MAX_PSTATE 6u
#define G14V27_T8103_MAX_FREQ_MHZ 1278u
#define G14V27_T8103_MAX_POWER_MW 19551u
#define G14V27_T8103_MIN_SRAM_MV 850u
#define G14V27_T8103_PWR_SAMPLE_MS 8u
#define G14V27_T8103_PWR_SAMPLE_AIC_CLKS 192000u /* 24000 kHz * 8 ms */

static const uint32_t g14v27_t8103_freq_mhz[G14V27_T8103_OPP_COUNT] = {
    0u, 396u, 528u, 720u, 924u, 1128u, 1278u,
};
static const uint32_t g14v27_t8103_volt_mv[G14V27_T8103_OPP_COUNT] = {
    400u, 603u, 640u, 690u, 784u, 862u, 931u,
};
static const uint32_t g14v27_t8103_sram_mv[G14V27_T8103_OPP_COUNT] = {
    850u, 850u, 850u, 850u, 850u, 862u, 931u,
};
/* Precomputed IEEE-754 f32 bits for COMMON26_HW_PERF_RELATIVE_A & RELATIVE_B */
static const uint32_t g14v27_t8103_rel_a_f32[G14V27_T8103_OPP_COUNT] = {
    UINT32_C(0x00000000), UINT32_C(0x4197f8c6), UINT32_C(0x41cffd47),
    UINT32_C(0x4217fe02), UINT32_C(0x426ffcdc), UINT32_C(0x42adff08),
    UINT32_C(0x42c80000),
};
static const uint32_t g14v27_t8103_rel_b_f32[G14V27_T8103_OPP_COUNT] = {
    UINT32_C(0x00000000), UINT32_C(0x00000000), UINT32_C(0x416f74ae),
    UINT32_C(0x4212f053), UINT32_C(0x426f74ae), UINT32_C(0x42a5fc85),
    UINT32_C(0x42c80001),
};

/* Precomputed IEEE-754 f32 constants for T8103 power/thermal controller (zero FP in KM) */
#define G14V27_SRAM_K_1_02 UINT32_C(0x3f828f5c)
#define G14V27_F32_1_0 UINT32_C(0x3f800000)
#define G14V27_F32_5_0 UINT32_C(0x40a00000)
#define G14V27_F32_15_0 UINT32_C(0x41700000)
#define G14V27_F32_95_0 UINT32_C(0x42be0000)
#define G14V27_F32_100_0 UINT32_C(0x42c80000)
#define G14V27_F32_400_0 UINT32_C(0x43c80000)
#define G14V27_F32_65536_0 UINT32_C(0x47800000)
#define G14V27_AVG_PWR_KI_DT UINT32_C(0x3d75c290)
#define G14V27_AVG_PWR_KP UINT32_C(0x40800000)
#define G14V27_FAST_DIE0_KP UINT32_C(0x40a00000)
#define G14V27_FAST_DIE0_KI_DT UINT32_C(0x3fcccccd)
#define G14V27_PPM_KP UINT32_C(0x40dccccd)
#define G14V27_PPM_KI_DT UINT32_C(0x3f3b645b)
#define G14V27_PWR_FILTER_A UINT32_C(0x3b516154)
#define G14V27_PWR_FILTER_A_NEG UINT32_C(0x3f7f2e9f)
#define G14V27_PWR_KI UINT32_C(0x3ca59586)
#define G14V27_PWR_KP UINT32_C(0x40a90fdb)
#define G14V27_PWR_MAX_POWER_F32 UINT32_C(0x4698be00)
#define G14V27_PWR_PSTATE_RELATED_K UINT32_C(0xbcfb676e)
#define G14V27_PPM_FILTER_A UINT32_C(0x3daaaaab)
#define G14V27_PPM_FILTER_A_NEG UINT32_C(0x3f6aaaab)
#define G14V27_PERF_FILTER_A UINT32_C(0x3e4ccccd)
#define G14V27_PERF_FILTER_A_NEG UINT32_C(0x3f4ccccd)
#define G14V27_PERF_FILTER_A2 UINT32_C(0x3ca3d70a)
#define G14V27_PERF_FILTER_A2_NEG UINT32_C(0x3f7ae148)
#define G14V27_PERF_KI UINT32_C(0x40fca970)
#define G14V27_PERF_KI2 UINT32_C(0x3e4a2121)
#define G14V27_PERF_KP UINT32_C(0x416b53d1)
#define G14V27_PERF_KP2 UINT32_C(0x40db53d0)
#define G14V27_BOOST_STATE_UNK_K UINT32_C(0x40a86bca)
#define G14V27_PWR_MIN_DC_F32 UINT32_C(0x42200000)
#define G14V27_MAX_PSTATE_SCALED_F32 UINT32_C(0x44160000)
#define G14V27_AVG_TGT_FILTER_A UINT32_C(0x3c03126f)
#define G14V27_AVG_TGT_FILTER_A_NEG UINT32_C(0x3f7df3b6)
#define G14V27_AVG_PWR_FILTER_A UINT32_C(0x3c03126f)
#define G14V27_AVG_PWR_FILTER_A_NEG UINT32_C(0x3f7df3b6)
#define G14V27_SE_FILTER_A UINT32_C(0x3de38e39)
#define G14V27_SE_FILTER_A_NEG UINT32_C(0x3f638e39)
#define G14V27_SE_FILTER_A1 UINT32_C(0x3eaaaaab)
#define G14V27_SE_FILTER_A1_NEG UINT32_C(0x3f2aaaaa)
#define G14V27_SE_KI_DT UINT32_C(0xbecccccd)
#define G14V27_SE_KI1_DT UINT32_C(0xbf4ccccd)
#define G14V27_SE_KP UINT32_C(0xc0a00000)
#define G14V27_SE_KP1 UINT32_C(0xc1200000)

/* Controller live telemetry offsets (LAYOUT_G14G: delta 0, PERF_WORDS in g14_v27_2_abi.rs) */
#define G14V27_CTRL_STATE_OFF 0x38u
#define G14V27_CTRL_TARGET_OFF 0x3cu
#define G14V27_CTRL_POWER_MW_OFF 0x188u
#define G14V27_CTRL_TEMP_C_OFF 0x184u
#define G14V27_POWER_SEQ_OFF 0x698u
#define G14V27_POWER_AVG_MW_OFF 0x690u

/* ---- Command & Stream Layouts (G13G / LAYOUT_G14G) --------------------------------- */

#define G14V27_CMD_RUN_VERTEX 0u
#define G14V27_CMD_RUN_FRAGMENT 1u
#define G14V27_CMD_RUN_COMPUTE 3u
#define G14V27_CMD_BARRIER 4u
#define G14V27_CMD_GROW_BUFFER 5u
#define G14V27_CMD_INIT_BUFFER 6u

#define G14V27_OP_START_VERTEX 5u
#define G14V27_OP_FINALIZE_VERTEX 6u
#define G14V27_OP_START_FRAGMENT 7u
#define G14V27_OP_FINALIZE_FRAGMENT 8u
#define G14V27_OP_START_COMPUTE 11u
#define G14V27_OP_FINISH_COMPUTE 12u
#define G14V27_OP_TIMESTAMP 3u
#define G14V27_OP_TIMESTAMP_START (UINT32_C(1) << 31)
#define G14V27_OP_STREAM_END UINT32_C(0x40000002)

#define G14V27_WAIT_VERTEX UINT32_C(0x100)
#define G14V27_WAIT_FRAGMENT UINT32_C(0x10000)
#define G14V27_WAIT_COMPUTE UINT32_C(0x800000)

/* Compute (COMPUTE_G14G & COMPUTE_G14X) */
#define G14V27_CP_CMD_BYTES 0x358u
#define G14V27_CP_CMD_BYTES_G14X 0x8e0u
#define G14V27_CP_TAIL_SHIFT_G14X 0x578u
#define G14V27_CP_REGS_OFF_G14X 0x20u
#define G14V27_CP_HELPER_CFG_G14X 0x758u
#define G14V27_CP_CDM_CONFIG_G14X UINT64_C(0x24201)
#define G14V27_CP_START_EVENT_SLOT_G14X 0x170u
#define G14V27_REG_LIST_SELF_OFF 0x700u
#define G14V27_REG_LIST_COUNT_OFF 0x708u
#define G14V27_REG_LIST_BYTES 0x720u
#define G14V27_CP_STREAM_BYTES 0x300u /* aligned to 0x40: 0x16c + 0x4c + 4 + 0x4c + 0x84 + 4 = 0x290 -> 0x2c0 */
#define G14V27_CP_POINTEE_OFF 0x18u
#define G14V27_CP_JP1_OFF 0x68u
#define G14V27_CP_STREAM_OFF 0x1e8u
#define G14V27_CP_JP2_OFF 0x1f4u
#define G14V27_CP_PREEMPT_OFF 0x220u
#define G14V27_CP_ENC_MASK_OFF 0x270u
#define G14V27_CP_SAMPLER_HEAP_OFF 0x284u
#define G14V27_CP_SAMPLER_COUNT_OFF 0x28cu
#define G14V27_CP_SAMPLER_MAX_OFF 0x290u
#define G14V27_CP_META_OFF 0x298u
#define G14V27_CP_FLUSH_STAMPS_OFF 0x2b4u
#define G14V27_CP_CMD_TIME_OFF 0x2c4u
#define G14V27_CP_TIMESTAMPS_OFF 0x2ccu
#define G14V27_CP_USER_TS_OFF 0x2dcu
#define G14V27_CP_FINISH_WORD_OFF 0x304u
#define G14V27_CP_TS_WORD0_OFF 0x314u
#define G14V27_CP_TS_WORD1_OFF 0x264u
#define G14V27_CP_LATCH_OFF 0x334u
#define G14V27_CP_START_FLAG_OFF 0x340u
#define G14V27_CP_START_BYTES 0x16cu
#define G14V27_CP_TS_BYTES 0x4cu
#define G14V27_CP_FINISH_BYTES 0x84u

/* Vertex (RENDER_G14G & RENDER_G14X) */
#define G14V27_VTX_CMD_BYTES 0x648u
#define G14V27_VTX_CMD_BYTES_G14X 0x960u
#define G14V27_VTX_TAIL_SHIFT_G14X 0x304u
#define G14V27_VTX_REGS_OFF_G14X 0x40u
#define G14V27_VTX_STREAM_BYTES 0x300u
#define G14V27_VTX_JP1_OFF 0x38u
#define G14V27_VTX_TILING_OFF 0x3bcu
#define G14V27_VTX_START_BYTES 0x19cu
#define G14V27_VTX_START_BYTES_G14X 0x1a4u
#define G14V27_VTX_FIN_BYTES 0x9cu
#define G14V27_VTX_STATS_SHIFT 4u
#define G14V27_INITBUF_AT 0xf00u
#define G14V27_INITBUF_SIZE 0x20u

/* RunVertexG13V13_5 JobParameters1 absolute offsets inside the 0x648 command */
#define G14V27_VTX_G13_UNK_0 0x38u
#define G14V27_VTX_G13_UNK_8 0x40u
#define G14V27_VTX_G13_UNK_C 0x44u
#define G14V27_VTX_G13_TVB_TILEMAP 0x48u
#define G14V27_VTX_G13_TPC 0x58u
#define G14V27_VTX_G13_TVB_HEAPMETA 0x60u
#define G14V27_VTX_G13_IOGPU_UNK_54 0x68u
#define G14V27_VTX_G13_IOGPU_UNK_56 0x70u
#define G14V27_VTX_G13_UTILE_CONFIG 0x80u
#define G14V27_VTX_G13_PPP_MSCTL 0x88u
#define G14V27_VTX_G13_TVB_LAYERMETA 0x90u
#define G14V27_VTX_G13_CORE_MASK 0xa0u
#define G14V27_VTX_G13_PREEMPT_BUF1 0xa8u
#define G14V27_VTX_G13_PREEMPT_BUF2 0xb0u
#define G14V27_VTX_G13_UNK_80 0xb8u
#define G14V27_VTX_G13_PREEMPT_BUF3 0xc0u
#define G14V27_VTX_G13_VDM_BASE 0xc8u
#define G14V27_VTX_G13_TILING_CONTROL 0xe0u
#define G14V27_VTX_G13_USC_EXEC_BASE_TA 0x118u
#define G14V27_VTX_G13_UNK_F0 0x128u
#define G14V27_VTX_G13_UNK_F8 0x130u
#define G14V27_VTX_G13_HELPER_PROGRAM 0x138u
#define G14V27_VTX_G13_HELPER_ARG 0x140u
#define G14V27_VTX_G13_UNK_118 0x150u
#define G14V27_VTX_JP2_PREEMPT_BUF1 0x4a4u

/* Fragment (RENDER_G14G & RENDER_G14X) */
#define G14V27_FRAG_CMD_BYTES 0x9b0u
#define G14V27_FRAG_CMD_BYTES_G14X 0xca0u
#define G14V27_FRAG_TAIL_SHIFT_G14X 0x2e8u
#define G14V27_FRAG_REGS_OFF_G14X 0x80u
#define G14V27_FRAG_STREAM_BYTES 0x340u
#define G14V27_FRAG_JP1_OFF 0x80u
#define G14V27_FRAG_JP2_OFF 0x3c8u
#define G14V27_FRAG_JP3_OFF 0x4b8u
#define G14V27_FRAG_START_BYTES 0x1b4u
#define G14V27_FRAG_START_BYTES_G14X 0x1bcu
#define G14V27_FRAG_FIN_BYTES 0xbcu
#define G14V27_FRAG_STATS_SHIFT 4u
#define G14V27_FRAG_STATS_SHIFT_G14X 8u
#define G14V27_OWN_BARRIER_AT 0xf40u
#define G14V27_OWN_BARRIER_SIZE 0x40u

/* Render scene & parameter-buffer info (LAYOUT_G14G & LAYOUT_G14X) */
#define G14V27_SCENE_BYTES 0x48u
#define G14V27_SCENE_BYTES_G14X 0x58u
#define G14V27_SCENE_USER_BUF_OFF 0x18u
#define G14V27_SCENE_STATS_OFF 0x30u
#define G14V27_SCENE_FRAG_WORD_OFF 0x3cu
#define G14V27_CONTROL_WORD_BYTES 0x40u
#define G14V27_RENDER_INFO_BYTES 0x90u

/* TilingParameters wire struct (0xa0 bytes at RunVertex + 0x3bc) */
struct agxw_g14v27_tiling_params {
    uint32_t rgn_size;
    uint32_t unk_4;
    uint32_t ppp_ctrl;
    uint16_t x_max;
    uint16_t y_max;
    uint32_t te_screen;
    uint32_t te_mtile1;
    uint32_t te_mtile2;
    uint32_t tiles_per_mtile;
    uint32_t tpc_stride;
    uint32_t unk_24;
    uint32_t unk_28;
    uint32_t helper_cfg;
    uint8_t pad[0x70];
};
_Static_assert(sizeof(struct agxw_g14v27_tiling_params) == 0xa0u,
               "G14 v27.2 TilingParameters size");

/* Event kinds on RX event ring (channel 13) */
#define G14V27_EVENT_FAULT 0u
#define G14V27_EVENT_TIMEOUT 4u
#define G14V27_EVENT_GROW 6u
#define G14V27_EVENT_CHANNEL_ERR 7u

/* Device-control ops on TX channel 12 */
#define G14V27_DEVCTL_GROW_REPLY 8u
#define G14V27_DEVCTL_IDLE 10u

/* Recovery snapshot entry flags: stopped tiler has (flags & 9) == 9 */
#define G14V27_SNAP_STOPPED_TILER_MASK 0x9u

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G14_V27_2_ABI_H */
