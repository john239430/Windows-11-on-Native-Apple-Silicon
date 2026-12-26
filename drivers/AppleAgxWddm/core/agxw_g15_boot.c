/* SPDX-License-Identifier: MIT */
/*
 * J516c (T6031, M3 Max, G15C, macOS 27.2 / 26B123 / RTKit-3514.41.1)
 * single-ASC GPU firmware startup and runtime transport, polled and WDK-free.
 *
 * Verified directly against live J516c 26B123 hardware/firmware ABI, live
 * J516c PMGR ADT voltage-states tables, and public Linux asahi g15/g16
 * backends (GPL-2.0-only OR MIT, MIT option used).
 */
#include "agxw_g15_boot.h"
#include <string.h>

#define PAGE UINT64_C(0x4000)
#define PA_MASK UINT64_C(0x3ffffffc000)
#define HOST_START UINT64_C(0xfffffc2000000000)
#define HOST_END UINT64_C(0xfffffc2ffc000000)
#define HOST_ALLOC_END UINT64_C(0xfffffc2ff8000000)
#define LOWER_BOOTSTRAP UINT64_C(0x7000000000)
#define LOWER_WORK_START UINT64_C(0x70f1000000)
#define LOWER_WORK_END UINT64_C(0x70ff000000)

/* T6031 SGX / PMGR / ASC MMIO offsets. */
#define PMGR_AFR 0xe80100u
#define PMGR_GFX 0xe80110u
#define PMGR_TARGET_MASK 0xfu
#define PMGR_ACTUAL_SHIFT 4u
#define PMGR_PS_OFF 0x0u
#define PMGR_PS_ACTIVE 0xfu

#define SGX_START_POKE 0xd14000u
#define SGX_START_POKE_VAL 0x70001u
#define SGX_ID_VERSION 0xd04000u
#define SGX_ID_COUNTS_1 0xd04010u
#define SGX_CORE_MASK_0 0xe01500u
#define SGX_CORE_MASK_1 0xe01504u
#define SGX_AXI2AF_104 0x1000104u
#define SGX_AXI2AF_108 0x1000108u
#define SGX_HOST_BLOCK 0xd60000u
#define SGX_HOST_READY 0xd60060u
#define SGX_SCRATCH_PROBE 0xd640c0u
#define SGX_FAULT_BANK 0xd800u
#define SGX_FAULT_STATUS 0xd8c0u
#define SGX_FAULT_ADDR 0xd8c8u
#define SGX_EXPECTED_VERSION 0x07041100u
#define SGX_EXPECTED_COUNTS_1 0x0021040au

#define ASC_CPU_CONTROL 0x0044u
#define ASC_CPU_STATUS 0x0048u
#define ASC_RUN_BIT 0x10u
#define ASC_A2I_CONTROL 0x8110u
#define ASC_I2A_CONTROL 0x8114u
#define ASC_A2I_SEND0 0x8800u
#define ASC_A2I_SEND1 0x8808u
#define ASC_I2A_RECV0 0x8830u
#define ASC_I2A_RECV1 0x8838u
#define MBOX_FULL (1u << 16)
#define MBOX_EMPTY (1u << 17)

/* PPL handoff page (J516c 26B123). */
#define PPL_MAGIC_27_2 UINT64_C(0x4b1d000000000003)
#define HANDOFF_MAGIC_AP 0x00u
#define HANDOFF_MAGIC_FW 0x08u
#define HANDOFF_LOCK_AP 0x10u
#define HANDOFF_LOCK_FW 0x11u
#define HANDOFF_TURN 0x14u
#define HANDOFF_SUSPENDED 0x638u /* 0 = awake / root[2] active, 1 = suspended */

#define TTB_VALID UINT64_C(1)
#define CONTEXT_MIN 1u
#define CONTEXT_MAX 63u
#define ROOT_MAGIC_G15C_26B123 UINT64_C(0x0c8a836f049604b8)
#define ROOT_MAGIC_G15S_26B123 UINT64_C(0x0c8a836f039404b8)

/* RTKit v12 (macOS 27.2 COPROC_PLACES_BUFFERS). */
#define EP_MGMT 0u
#define EP_CRASHLOG 1u
#define EP_SYSLOG 2u
#define EP_DEBUG 3u
#define EP_IOREPORT 4u
#define EP_OSLOG 8u
#define EP_FIRMWARE 0x20u
#define EP_DOORBELL 0x21u

#define MGMT_TYPE(m) ((uint32_t)(((m) >> 52) & 0xffu))
#define MGMT_HELLO 1u
#define MGMT_HELLO_REPLY 2u
#define MGMT_STARTEP 5u
#define MGMT_STARTEP_FLAG_START 2u
#define MGMT_SET_IOP_PWR 6u
#define MGMT_IOP_PWR_ACK 7u
#define MGMT_EPMAP 8u
#define MGMT_EPMAP_REPLY 8u
#define MGMT_AP_PWR 11u
#define PWR_STATE_ON 0x20u
#define RTKIT_VERSION 12u

#define EP_INITDATA (UINT64_C(0x0081) << 48)
#define EP_INITDATA_ADDR_MASK UINT64_C(0xfffffffffff)
#define EP_RING_SERVICE (UINT64_C(0x0042) << 48)
#define MSG_LOG_BUFFER (UINT64_C(0x9) << 52)
#define LOG_BUFFER_SIZE 0x8000u
#define LOG_BUFFER_PAGES_4K 8u

/* DevCtl & FirmwareData offsets (J516c 26B123). */
#define DEVCTL_OP_IMPORT_GLOBALS 0x30u /* True G15C 26B123 IMPORT_GLOBALS */
#define DEVCTL_OP_START 0x0au
#define DEVCTL_RECORD_SIZE 0x40u
#define EVENT_RECORD_SIZE 0x48u
#define SUBMIT_RECORD_SIZE 0x18u
#define STATE_READ 0x00u
#define STATE_COMPLETION 0x10u
#define STATE_WRITE 0x20u
#define LOG_SUBRINGS 9u
#define LOG_SUBRING_SLOTS 256u
#define LOG_STATE_STRIDE 0x30u
#define FWDATA_FWCTL 0x5168u
#define FWDATA_GENERATION 0x5180u
#define FWDATA_PHASE 0x5190u
#define FWDATA_SCHEDULER 0x51b4u
#define FWDATA_TALLY 0xedc8u
#define CTRL_READY 0x14u

/* Timeouts (microseconds). */
#define WAIT_POWER_US 5000u
#define WAIT_HANDOFF_LOCK_US 20000u
#define WAIT_TX_BOOT_US 12000000u
#define WAIT_TX_RUN_US 1500000u
#define WAIT_BOOT_US 10000000u
#define WAIT_DEVCTL_US 5000000u
#define WAIT_STOP_US 2500000u
#define RX_RING_CAP AGXW_G17_RX_RING

/* Exact G15C 26B123 31-object base sizes (GLOBALS/MAIN/POWER_PERFORMANCE overridden per chip). */
static const uint32_t g15_init_sizes[AGXW_G15_ID_COUNT] = {
    0xc8u,    /* 0  ROOT */
    0x4000u,  /* 1  BRN */
    0x4b8u,   /* 2  RUNTIME (FwCached) */
    0x1260u,  /* 3  GLOBALS (T6031: 0x1260; T8122/T6030/T8132: 0xe4c) */
    0x20u,    /* 4  CONTROL */
    0xedd0u,  /* 5  FIRMWARE_DATA */
    0x698u,   /* 6  POWER */
    0x4000u,  /* 7  DYNAMIC */
    0x2790u,  /* 8  MAIN (T6031/T6030: 0x2790; T8122/T8132: 0x2788) */
    0x9c68u,  /* 9  POWER_PERFORMANCE (T6031: 0x9c68; T8122/T6030/T8132: 0x6c48) */
    0x88u,    /* 10 TIMER */
    0xc18u,   /* 11 ACTIVITY_TILER (FwCached) */
    0x1248u,  /* 12 ACTIVITY_FRAGMENT (FwCached) */
    0xe10u,   /* 13 ACTIVITY_COMPUTE (FwCached) */
    0x60u,    /* 14 ACTIVITY_RECOVERY */
    0x1b0u,   /* 15 LOG_STATE (9 x 0x30) */
    0x28800u, /* 16 LOG_ENTRIES */
    0x79800u, /* 17 LOG_DATA */
    0x4000u,  /* 18 FWCTL */
    0x30u,    /* 19 DEVCTRL_STATE */
    0x4000u,  /* 20 DEVCTRL_RING (256 x 0x40) */
    0x30u,    /* 21 KTRACE_STATE */
    0x9000u,  /* 22 KTRACE_DATA */
    0x30u,    /* 23 STATISTICS_STATE */
    0x4800u,  /* 24 STATISTICS_DATA (256 x 0x48) */
    0x4u,     /* 25 TEMPERATURE */
    0x30u,    /* 26 EVENT_STATE */
    0x4800u,  /* 27 EVENT_DATA (256 x 0x48) */
    0x4000u,  /* 28 RETENTION */
    0x4000u,  /* 29 UMA (Shared + lower 0x70_0000_0000) */
    0x4000u   /* 30 PARAMETER (Shared + lower 0x70_0000_8000) */
};

/* IO-map descriptor (MAIN + 0x640, stride 0x28). When length > requested, maps
 * 2 banks of `requested` bytes at adjacent VAs and discontiguous PAs (+0x2000000). */
struct g15_iomap_desc {
    uint8_t slot;
    uint8_t mode; /* 2 = MMIO_RW, 0 = MMIO_RO */
    uint32_t length;
    uint32_t requested;
    uint64_t pa;
    uint64_t tag;
};

/* 25 verified T6031 G15C 26B123 IO-map slots (matches Linux G15C_LOADERS / MMIO_G15C_WINS,
 * including Slot 1 TempSensors, Slot 3 8-bank MCC +0x2000000, and Slot 44 Metrology). */
static const struct g15_iomap_desc g15_iomaps[] = {
    {0u,  2u, 0x4000u,  0x4000u,  UINT64_C(0x292414000), 0u},        /* GPCAICSWInt */
    {1u,  0u, 0x4000u,  0x4000u,  UINT64_C(0x290444000), 0u},        /* TempSensors */
    {3u,  2u, 0xc0000u, 0x18000u, UINT64_C(0x2201c4000), 0u},        /* 8-bank MCC (+0x2000000) */
    {4u,  0u, 0x4000u,  0x4000u,  UINT64_C(0x29244c000), 0u},        /* AICBankedRegisters */
    {9u,  2u, 0x4000u,  0x4000u,  UINT64_C(0x2903d0000), 0u},        /* PushTelemetryDashboard */
    {10u, 0u, 0x4000u,  0x4000u,  UINT64_C(0x2903c0000), 0u},        /* PushTelemetryDashboardRead */
    {11u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x2903d8000), 0u},        /* PushTelemetryDashboardCfg */
    {12u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x3c945c000), 0u},        /* ANE0Registers */
    {14u, 0u, 0x8000u,  0x8000u,  UINT64_C(0x290400000), 0u},        /* MTRPMSRegisters */
    {15u, 0u, 0x24000u, 0x24000u, UINT64_C(0x2a4dc0000), 0u},        /* AONPTDSpace */
    {17u, 2u, 0x20000u, 0x20000u, UINT64_C(0x408000000), 0u},        /* RGX */
    {18u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x408eb4000), 0u},        /* AFRClkGenRegisters */
    {22u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x409000000), 0u},        /* GFXCAXI2AFRegisters */
    {31u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x408d04000), 0xd04000u}, /* FenderRegsGFenderCfg */
    {33u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x408d50000), 0xd50000u}, /* CRERegisters (0xd50000!) */
    {34u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x408d10000), 0xd10000u}, /* FenderRegsGCPMS */
    {36u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x408d40000), 0xd40000u}, /* FenderRegsMCW */
    {37u, 2u, 0x20000u, 0x20000u, UINT64_C(0x408d60000), 0xd60000u}, /* FenderRegsScratchRam 0x20000 */
    {38u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x408d44000), 0xd44000u}, /* FenderRegsBumper */
    {39u, 2u, 0x4000u,  0x200u,   UINT64_C(0x408d4c000), 0xd4c000u}, /* FenderRegsPRC */
    {40u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x408e00000), 0xe00000u}, /* FenderRegsDFenderMGPUCfg RW */
    {42u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x408e40000), 0xe40000u}, /* FenderRegsDFenderCSCfg */
    {44u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x408e08000), 0u},        /* MetrologySensors */
    {45u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x408e1c000), 0xe1c000u}, /* GFXCLKGENMGPU */
    {48u, 2u, 0x4000u,  0x50u,    UINT64_C(0x408e60000), 0xe60000u}, /* FenderRegsAFRNIA */
};

/* Live J514s (T6030, G15S) 22 IO-map slots + Slot 20 AFR (SGX+0x3000000, 0x2a4000). */
static const struct g15_iomap_desc g15s_iomaps[23] = {
    {0u,  2u, 0x4000u,   0x4000u,   UINT64_C(0x351014000), 0u},        /* GPCAICSWInt */
    {4u,  0u, 0x4000u,   0x4000u,   UINT64_C(0x35104c000), 0u},        /* AICBankedRegisters */
    {9u,  2u, 0x4000u,   0x4000u,   UINT64_C(0x3503d0000), 0u},        /* PushTelemetryDashboard */
    {10u, 0u, 0x4000u,   0x4000u,   UINT64_C(0x3503c0000), 0u},        /* PushTelemetryDashboardRead */
    {11u, 2u, 0x4000u,   0x4000u,   UINT64_C(0x3503d8000), 0u},        /* PushTelemetryDashboardCfg */
    {12u, 2u, 0x4000u,   0x4000u,   UINT64_C(0x30945c000), 0u},        /* ANE0Registers */
    {14u, 0u, 0x8000u,   0x8000u,   UINT64_C(0x350400000), 0u},        /* MTRPMSRegisters */
    {15u, 0u, 0x24000u,  0x24000u,  UINT64_C(0x364dc0000), 0u},        /* AONPTDSpace */
    {17u, 2u, 0x20000u,  0x20000u,  UINT64_C(0x290000000), 0u},        /* RGX */
    {18u, 2u, 0x4000u,   0x4000u,   UINT64_C(0x290eb4000), 0u},        /* AFRClkGenRegisters */
    {22u, 2u, 0x8000u,   0x8000u,   UINT64_C(0x291000000), 0u},        /* GFXCAXI2AFRegisters */
    {31u, 2u, 0x8000u,   0x8000u,   UINT64_C(0x290d04000), 0xd04000u}, /* FenderRegsGFenderCfg */
    {33u, 2u, 0x8000u,   0x8000u,   UINT64_C(0x290d50000), 0xd50000u}, /* CRERegisters */
    {34u, 2u, 0x4000u,   0x4000u,   UINT64_C(0x290d10000), 0xd10000u}, /* FenderRegsGCPMS */
    {36u, 2u, 0x4000u,   0x4000u,   UINT64_C(0x290d40000), 0xd40000u}, /* FenderRegsMCW */
    {37u, 2u, 0x20000u,  0x20000u,  UINT64_C(0x290d60000), 0xd60000u}, /* FenderRegsScratchRam */
    {38u, 2u, 0x4000u,   0x4000u,   UINT64_C(0x290d44000), 0xd44000u}, /* FenderRegsBumper */
    {39u, 2u, 0x4000u,   0x200u,    UINT64_C(0x290d4c000), 0xd4c000u}, /* FenderRegsPRC */
    {40u, 2u, 0x4000u,   0x4000u,   UINT64_C(0x290e00000), 0xe00000u}, /* FenderRegsDFenderMGPUCfg */
    {42u, 2u, 0x4000u,   0x4000u,   UINT64_C(0x290e40000), 0xe40000u}, /* FenderRegsDFenderCSCfg */
    {45u, 2u, 0x4000u,   0x4000u,   UINT64_C(0x290e1c000), 0xe1c000u}, /* GFXCLKGENMGPU */
    {48u, 2u, 0x4000u,   0x50u,     UINT64_C(0x290e60000), 0xe60000u}, /* FenderRegsAFRNIA */
    {20u, 2u, 0x2a4000u, 0x2a4000u, UINT64_C(0x293000000), 0u},        /* kAGFIPIORegionTypeAFRRegisters */
};

/* 16 T8122 (M3 G15G) 26B123 IO-map slots (Linux g16/fw/initdata.rs G15G_LOADERS + slots_26b123). */
static const struct g15_iomap_desc g15g_iomaps[] = {
    {0u,  2u, 0x4000u,  0x4000u,  UINT64_C(0x2d1014000), 0u},
    {3u,  2u, 0x30000u, 0x18000u, UINT64_C(0x2201c4000), 0u}, /* 2-bank MCC (+0x2000000) */
    {9u,  2u, 0x1000u,  0x1000u,  UINT64_C(0x2d03d0000), 0u},
    {10u, 0u, 0x2000u,  0x2000u,  UINT64_C(0x2d03c0000), 0u},
    {12u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x31145c000), 0u},
    {14u, 0u, 0x8000u,  0x8000u,  UINT64_C(0x2d0280000), 0u},
    {17u, 2u, 0x20000u, 0x20000u, UINT64_C(0x290000000), 0u},
    {31u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x290d04000), 0xd04000u},
    {32u, 2u, 0x1000u,  0x1000u,  UINT64_C(0x290d0d000), 0xd0d000u},
    {33u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x290d50000), 0xd50000u},
    {34u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x290d10000), 0xd10000u},
    {36u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x290d40000), 0xd40000u},
    {37u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x290d60000), 0xd60000u},
    {40u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x290e00000), 0xe00000u},
    {44u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x290e08000), 0u},
    {45u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x290e1c000), 0xe1c000u},
};

/* 18 T8132 (M4 G16G) 26B123 IO-map slots (Linux g16/fw/initdata.rs LOADERS + slots_26b123). */
static const struct g15_iomap_desc g16g_iomaps[] = {
    {0u,  2u, 0x4000u,  0x4000u,  UINT64_C(0x381014000), 0u},
    {3u,  2u, 0x30000u, 0x18000u, UINT64_C(0x2201c4000), 0u}, /* 2-bank MCC (+0x2000000) */
    {9u,  2u, 0x1000u,  0x1000u,  UINT64_C(0x3803d0000), 0u},
    {10u, 0u, 0x2000u,  0x2000u,  UINT64_C(0x3803c0000), 0u},
    {12u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x50165c000), 0u},
    {14u, 0u, 0x8000u,  0x8000u,  UINT64_C(0x380280000), 0u},
    {15u, 0u, 0x24000u, 0x24000u, UINT64_C(0x38c840000), 0u},
    {17u, 2u, 0x20000u, 0x20000u, UINT64_C(0x300000000), 0u},
    {22u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x301000000), 0u},
    {31u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x300d04000), 0xd04000u},
    {32u, 2u, 0x1000u,  0x1000u,  UINT64_C(0x300d0d000), 0xd0d000u},
    {33u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x300d58000), 0xd58000u},
    {34u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x300d10000), 0xd10000u},
    {36u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x300d40000), 0xd40000u},
    {37u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x300d60000), 0xd60000u},
    {44u, 2u, 0x8000u,  0x8000u,  UINT64_C(0x300e08000), 0u},
    {45u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x300e1c000), 0xe1c000u},
    {46u, 2u, 0x4000u,  0x4000u,  UINT64_C(0x300e1f800), 0u},
};

static const struct g15_iomap_desc *g15_chip_iomaps(uint32_t chip_id, size_t *out_count)
{
    switch (chip_id)
    {
    case 0x8122u:
        *out_count = sizeof(g15g_iomaps) / sizeof(g15g_iomaps[0]);
        return g15g_iomaps;
    case 0x6030u:
        *out_count = sizeof(g15s_iomaps) / sizeof(g15s_iomaps[0]);
        return g15s_iomaps;
    case 0x8132u:
        *out_count = sizeof(g16g_iomaps) / sizeof(g16g_iomaps[0]);
        return g16g_iomaps;
    case 0x6031u:
    case 0x6034u:
    default:
        *out_count = sizeof(g15_iomaps) / sizeof(g15_iomaps[0]);
        return g15_iomaps;
    }
}

static const struct agxw_g15_chip_spec g15_spec_t6031 = {
    .chip_id = 0x6031u,
    .gpu_generation = 15u,
    .gpu_hal_generation = 0u,
    .num_clusters = 4u,
    .cores_per_cluster = 10u,
    .id_ver_val = SGX_EXPECTED_VERSION,
    .id_ver_mask = 0xffffffffu,
    .id_cnt_val = SGX_EXPECTED_COUNTS_1,
    .id_cnt_mask = 0xffffffffu,
    .pmgr_afr = PMGR_AFR,
    .pmgr_gfx = PMGR_GFX,
    .fault_banks = 16u,
    .min_text_size = AGXW_G15C_TEXT_SIZE,
    .min_data_size = AGXW_G15C_DATA_SIZE,
    .root_magic = ROOT_MAGIC_G15C_26B123,
    .empty_loader_modes = (UINT64_C(1) << 2) | (UINT64_C(0xf) << 5) |
                          (UINT64_C(1) << 20) | (UINT64_C(7) << 25) |
                          (UINT64_C(1) << 32) | (UINT64_C(1) << 35) |
                          (UINT64_C(1) << 43) | (UINT64_C(3) << 46) |
                          (UINT64_C(0xf) << 52) | (UINT64_C(1) << 58),
    .globals_size = 0x1260u,
    .main_size = 0x2790u,
    .power_perf_size = 0x9c68u,
    .globals_soft_fault_off = 0x1235u,
    .globals_cmd_sub_off = 0x74u,
    .globals_extra_off = 0x1239u,
    .power_temp_ptr_off = 0x4bb0u,
    .power_state_bound_off = 0u,
    .main_core_slots = 0u,
    .devctl_op_import_globals = DEVCTL_OP_IMPORT_GLOBALS,
    .devctl_op_nop = 0u,
    .dvfs_count = 9u,
    .top_state = 8u,
    .work_abi = AGXW_G15_WORK_ABI_T6031,
    .axi2af = 1u,
    .tx_ring_header = 0u,
    .host_block_ready = 1u,
    .is_g15g_power_policy = 0u,
    .is_g15s_main_policy = 1u,
    .is_t6031_legacy = 1u,
    .freq_a = {0u, 338u, 618u, 796u, 924u, 1056u, 1182u, 1312u, 1380u, 0u, 0u},
    .freq_b = {0u, 338u, 618u, 796u, 832u, 952u, 1064u, 1182u, 1242u, 0u, 0u},
    .core_mv = {125u, 615u, 675u, 725u, 765u, 795u, 860u, 930u, 960u, 0u, 0u},
    .sram_mv = {815u, 815u, 815u, 815u, 815u, 815u, 860u, 930u, 960u, 0u, 0u},
};

static const struct agxw_g15_chip_spec g15_spec_t8122 = {
    .chip_id = 0x8122u,
    .gpu_generation = 15u,
    .gpu_hal_generation = 0u,
    .num_clusters = 1u,
    .cores_per_cluster = 10u,
    .id_ver_val = 0x07022000u,
    .id_ver_mask = 0xffffff00u,
    .id_cnt_val = 0x00010100u,
    .id_cnt_mask = 0x000fff00u,
    .pmgr_afr = 0u,
    .pmgr_gfx = 0xe801e0u,
    .fault_banks = 1u,
    .min_text_size = UINT64_C(0x64000),
    .min_data_size = UINT64_C(0xb4000),
    .root_magic = UINT64_C(0x0c8a836f039404b8),
    .empty_loader_modes = (UINT64_C(1) << 2) | (UINT64_C(7) << 5) | (UINT64_C(1) << 35) |
                          (UINT64_C(3) << 38) | (UINT64_C(3) << 42) | (UINT64_C(7) << 46),
    .globals_size = 0xe4cu,
    .main_size = 0x2788u,
    .power_perf_size = 0x6c48u,
    .globals_soft_fault_off = 0xe2du,
    .globals_cmd_sub_off = 0x7cu,
    .globals_extra_off = 0u,
    .power_temp_ptr_off = 0x3b98u,
    .power_state_bound_off = 0x62b4u,
    .main_core_slots = 0u,
    .devctl_op_import_globals = 0x35u,
    .devctl_op_nop = 0x19u,
    .dvfs_count = 9u,
    .top_state = 8u,
    .work_abi = AGXW_G15_WORK_ABI_G15S,
    .axi2af = 0u,
    .tx_ring_header = 0u,
    .host_block_ready = 1u,
    .is_g15g_power_policy = 1u,
    .is_g15s_main_policy = 0u,
    .is_t6031_legacy = 0u,
    .freq_a = {0u, 338u, 618u, 796u, 924u, 1056u, 1182u, 1312u, 1398u, 0u, 0u},
    .freq_b = {0u, 338u, 618u, 796u, 832u, 952u, 1064u, 1182u, 1260u, 0u, 0u},
    .core_mv = {125u, 615u, 675u, 725u, 765u, 795u, 860u, 930u, 960u, 0u, 0u},
    .sram_mv = {815u, 815u, 815u, 815u, 815u, 815u, 860u, 930u, 960u, 0u, 0u},
};

/* Live-verified J514s (T6030, M3 Pro, G15S) macOS 27.2 / 26B123 StateBlock ABI. */
static const struct agxw_g15_chip_spec g15_spec_t6030 = {
    .chip_id = 0x6030u,
    .gpu_generation = 15u,
    .gpu_hal_generation = 0u,
    .num_clusters = 2u,
    .cores_per_cluster = 10u,
    .id_ver_val = 0x07030000u,
    .id_ver_mask = 0xffff0000u,
    .id_cnt_val = 0x00010200u,
    .id_cnt_mask = 0x000fff00u,
    .pmgr_afr = PMGR_AFR,
    .pmgr_gfx = PMGR_GFX,
    .fault_banks = 2u,
    .min_text_size = AGXW_G15C_TEXT_SIZE,
    .min_data_size = AGXW_G15C_DATA_SIZE,
    .root_magic = ROOT_MAGIC_G15S_26B123,
    .empty_loader_modes = 0u,
    .globals_size = 0x1260u,
    .main_size = 0x2790u,
    .power_perf_size = 0x9c68u,
    .globals_soft_fault_off = 0x0e2du,
    .globals_cmd_sub_off = 0x74u,
    .globals_extra_off = 0x0e31u,
    .power_temp_ptr_off = 0x3b98u,
    .power_state_bound_off = 0u,
    .main_core_slots = 20u,
    .devctl_op_import_globals = DEVCTL_OP_IMPORT_GLOBALS,
    .devctl_op_nop = 0u,
    .dvfs_count = 9u,
    .top_state = 8u,
    .work_abi = AGXW_G15_WORK_ABI_T6031,
    .axi2af = 1u,
    .tx_ring_header = 0u,
    .host_block_ready = 1u,
    .is_g15g_power_policy = 0u,
    .is_g15s_main_policy = 1u,
    .is_t6031_legacy = 1u,
    .freq_a = {0u, 338u, 618u, 796u, 924u, 1056u, 1182u, 1312u, 1380u, 0u, 0u},
    .freq_b = {0u, 338u, 618u, 796u, 832u, 952u, 1064u, 1182u, 1242u, 0u, 0u},
    .core_mv = {125u, 660u, 700u, 720u, 760u, 820u, 885u, 950u, 970u, 0u, 0u},
    .sram_mv = {810u, 810u, 810u, 810u, 810u, 820u, 885u, 950u, 970u, 0u, 0u},
};

static const struct agxw_g15_chip_spec g15_spec_t8132 = {
    .chip_id = 0x8132u,
    .gpu_generation = 16u,
    .gpu_hal_generation = 200u,
    .num_clusters = 1u,
    .cores_per_cluster = 10u,
    .id_ver_val = 0x0a021100u,
    .id_ver_mask = 0xffffffffu,
    .id_cnt_val = 0x0011010au,
    .id_cnt_mask = 0xffffffffu,
    .pmgr_afr = 0u,
    .pmgr_gfx = 0xe80250u,
    .fault_banks = 8u,
    .min_text_size = UINT64_C(0x64000),
    .min_data_size = UINT64_C(0xd0000),
    .root_magic = UINT64_C(0x0c8a836f039204b8),
    .empty_loader_modes = 0u,
    .globals_size = 0xe4cu,
    .main_size = 0x2788u,
    .power_perf_size = 0x6c48u,
    .globals_soft_fault_off = 0xe2cu,
    .globals_cmd_sub_off = 0x7cu,
    .globals_extra_off = 0u,
    .power_temp_ptr_off = 0x3b98u,
    .power_state_bound_off = 0u,
    .main_core_slots = 0u,
    .devctl_op_import_globals = 0x35u,
    .devctl_op_nop = 0x19u,
    .dvfs_count = 10u,
    .top_state = 9u,
    .work_abi = AGXW_G15_WORK_ABI_G16G,
    .axi2af = 1u,
    .tx_ring_header = 0u,
    .host_block_ready = 1u,
    .is_g15g_power_policy = 0u,
    .is_g15s_main_policy = 0u,
    .is_t6031_legacy = 0u,
    .freq_a = {0u, 338u, 618u, 796u, 924u, 1056u, 1182u, 1312u, 1398u, 1470u, 0u},
    .freq_b = {0u, 338u, 618u, 796u, 832u, 952u, 1064u, 1182u, 1260u, 1320u, 0u},
    .core_mv = {125u, 615u, 675u, 725u, 765u, 795u, 855u, 915u, 945u, 975u, 0u},
    .sram_mv = {815u, 815u, 815u, 815u, 815u, 815u, 855u, 915u, 945u, 975u, 0u},
};

const struct agxw_g15_chip_spec *agxw_g15_chip_lookup(uint32_t chip_id)
{
    switch (chip_id)
    {
    case 0u:
    case 0x6031u:
    case 0x6034u:
        return &g15_spec_t6031;
    case 0x8122u:
        return &g15_spec_t8122;
    case 0x6030u:
        return &g15_spec_t6030;
    case 0x8132u:
        return &g15_spec_t8132;
    default:
        return NULL;
    }
}
/* Live J516c PMGR DVFS states (voltage-states9/14/15/16 + sram, 9 grouped firmware states 0..8). */
#define G15C_DVFS_COUNT 9u
#define G15C_TOP_STATE 8u
static const uint32_t g15c_freq_a[G15C_DVFS_COUNT] = {
    0u, 338u, 618u, 796u, 924u, 1056u, 1182u, 1312u, 1380u
};
static const uint32_t g15c_freq_b[G15C_DVFS_COUNT] = {
    0u, 338u, 618u, 796u, 832u, 952u, 1064u, 1182u, 1242u
};
static const uint32_t g15c_core_mv[G15C_DVFS_COUNT][4] = {
    {125u, 125u, 125u, 125u},
    {615u, 615u, 600u, 640u},
    {675u, 675u, 660u, 675u},
    {725u, 725u, 715u, 730u},
    {765u, 765u, 760u, 770u},
    {795u, 795u, 795u, 805u},
    {860u, 860u, 855u, 860u},
    {930u, 930u, 925u, 920u},
    {960u, 960u, 950u, 945u},
};
static const uint32_t g15c_sram_mv[G15C_DVFS_COUNT][4] = {
    {815u, 815u, 815u, 815u},
    {815u, 815u, 815u, 815u},
    {815u, 815u, 815u, 815u},
    {815u, 815u, 815u, 815u},
    {815u, 815u, 815u, 815u},
    {815u, 815u, 815u, 815u},
    {860u, 860u, 855u, 860u},
    {930u, 930u, 925u, 920u},
    {960u, 960u, 950u, 945u},
};
/* Live J514s (T6030, G15S) PMGR DVFS voltages (voltage-states9 & voltage-states9-sram). */
static const uint32_t g15s_core_mv[G15C_DVFS_COUNT] = {
    125u, 660u, 700u, 720u, 760u, 820u, 885u, 950u, 970u
};
static const uint32_t g15s_sram_mv[G15C_DVFS_COUNT] = {
    810u, 810u, 810u, 810u, 810u, 820u, 885u, 950u, 970u
};
static const uint32_t g15c_rel_power[G15C_DVFS_COUNT] = {
    0u, 11u, 23u, 33u, 44u, 55u, 71u, 90u, 100u
};
static const uint32_t g15c_primary_idx[G15C_DVFS_COUNT] = {
    0u, 1u, 2u, 3u, 5u, 7u, 9u, 11u, 13u
};
static const uint32_t g15c_secondary_idx[G15C_DVFS_COUNT] = {
    0u, 1u, 2u, 3u, 4u, 6u, 8u, 10u, 12u
};

/* Live J516c CS / AFR states (voltage-states31: 7 states 0..6, top = 6). */
#define G15C_CSAFR_COUNT 7u
#define G15C_CSAFR_TOP 6u
static const uint32_t g15c_csafr_freq[G15C_CSAFR_COUNT] = {
    0u, 400u, 552u, 760u, 980u, 1098u, 1200u
};
static const uint32_t g15c_csafr_mv[G15C_CSAFR_COUNT] = {
    125u, 630u, 675u, 715u, 795u, 850u, 870u
};
static const uint32_t g15c_csafr_sram_mv[G15C_CSAFR_COUNT] = {
    815u, 815u, 815u, 815u, 815u, 850u, 870u
};

/* ---- Low-level volatile & unaligned helpers ---------------------------------------- */

static uint32_t ld32(const uint8_t *p, size_t off)
{
    return *(const volatile uint32_t *)(p + off);
}
static void st32(uint8_t *p, size_t off, uint32_t v)
{
    *(volatile uint32_t *)(p + off) = v;
}
static uint64_t ld64(const uint8_t *p, size_t off)
{
    return *(const volatile uint64_t *)(p + off);
}
static void st64(uint8_t *p, size_t off, uint64_t v)
{
    *(volatile uint64_t *)(p + off) = v;
}
static uint8_t ld8(const uint8_t *p, size_t off)
{
    return *(const volatile uint8_t *)(p + off);
}
static void st8(uint8_t *p, size_t off, uint8_t v)
{
    *(volatile uint8_t *)(p + off) = v;
}
static void put32u(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0] = (uint8_t)(v & 0xffu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xffu);
    p[off + 2] = (uint8_t)((v >> 16) & 0xffu);
    p[off + 3] = (uint8_t)((v >> 24) & 0xffu);
}
static void put64u(uint8_t *p, size_t off, uint64_t v)
{
    put32u(p, off, (uint32_t)v);
    put32u(p, off + 4u, (uint32_t)(v >> 32));
}

static int hw_off(struct agxw_g17_boot *b)
{
    if (!b->powered_off)
        return 0;
    if (b->refused_after_off != UINT32_MAX)
        b->refused_after_off++;
    return 1;
}
static uint32_t hw_r32(struct agxw_g17_boot *b, uint32_t w, uint32_t off)
{
    return hw_off(b) ? 0xffffffffu : b->ops.read32(b->ops.context, w, off);
}
static void hw_w32(struct agxw_g17_boot *b, uint32_t w, uint32_t off, uint32_t v)
{
    if (!hw_off(b))
        b->ops.write32(b->ops.context, w, off, v);
}
static uint64_t hw_r64(struct agxw_g17_boot *b, uint32_t w, uint32_t off)
{
    return hw_off(b) ? UINT64_MAX : b->ops.read64(b->ops.context, w, off);
}
static void hw_w64(struct agxw_g17_boot *b, uint32_t w, uint32_t off, uint64_t v)
{
    if (!hw_off(b))
        b->ops.write64(b->ops.context, w, off, v);
}
static void barrier(struct agxw_g17_boot *b)
{
    if (b->ops.barrier != NULL)
        b->ops.barrier(b->ops.context);
}
static void clean_poc(struct agxw_g17_boot *b, const void *ptr, size_t len)
{
    if (b->ops.clean_poc != NULL && ptr != NULL && len != 0u)
        b->ops.clean_poc(b->ops.context, ptr, len);
}
static void hw_tlbi_all(struct agxw_g17_boot *b)
{
    if (!hw_off(b) && b->ops.tlbi_all != NULL)
        b->ops.tlbi_all(b->ops.context);
}
static void hw_tlbi_asid(struct agxw_g17_boot *b, uint32_t asid)
{
    if (hw_off(b))
        return;
    if (b->ops.tlbi_asid != NULL)
        b->ops.tlbi_asid(b->ops.context, asid);
    else if (b->ops.tlbi_all != NULL)
        b->ops.tlbi_all(b->ops.context);
}
static uint64_t ticks(const struct agxw_g17_boot *b)
{
    return b->ops.counter != NULL ? b->ops.counter(b->ops.context) : 0u;
}
static int timed_out(const struct agxw_g17_boot *b, uint64_t start, uint32_t us,
                     uint64_t iters, uint64_t max_iters)
{
    uint64_t now = ticks(b);
    if (b->ticks_per_us != 0u && now > start &&
        now - start >= (uint64_t)us * b->ticks_per_us)
        return 1;
    return iters >= max_iters;
}
static void enter(struct agxw_g17_boot *b, enum agxw_g17_stage stage)
{
    b->trace.stage = (uint32_t)stage;
}
static int fail(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    if (b->trace.failed_stage == 0u)
    {
        b->trace.failed_stage = b->trace.stage;
        b->trace.status = status;
        b->trace.detail = detail;
    }
    return status;
}

/* ---- Exact UAT protection tables (verified vs g16/hw.rs & agx_uat.c) --------------- */

static struct ntasi_agx_uat_prot g15_prot(uint32_t cls)
{
    switch (cls)
    {
    case AGXW_G15_PROT_FW: /* 0x00c000000000044b */
        return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 2, 0, 0};
    case AGXW_G15_PROT_SHARED: /* 0x00e000000000040b */
        return (struct ntasi_agx_uat_prot){1, 0, 1, 1, 2, 0, 0};
    case AGXW_G15_PROT_FW_CACHED: /* 0x00c0000000000443 */
        return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 0, 0, 0};
    case AGXW_G15_PROT_SHARED_CACHED: /* 0x00e0000000000403 */
        return (struct ntasi_agx_uat_prot){1, 0, 1, 1, 0, 0, 0};
    case AGXW_G15_PROT_MMIO_RW: /* 0x00c0000000000447 */
        return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 1, 0, 0};
    case AGXW_G15_PROT_MMIO_RO: /* 0x0080000000000447 */
        return (struct ntasi_agx_uat_prot){1, 1, 0, 0, 1, 0, 0};
    default:
        return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 2, 0, 0};
    }
}

/* Context-0 lower alias: 0x00c0000000000c8b (GPU RW NC, non-global). */
static const struct ntasi_agx_uat_prot g15_prot_lower = {1, 2, 1, 0, 2, 0, 1};

/* ---- Clock admission (matches agxw_agx3_boot.c) ------------------------------------- */

static int admit_clock(struct agxw_g17_boot *b)
{
    struct agxw_g17_clock_record *r = &b->clock;
    uint64_t hz = b->config.counter_hz;
    uint64_t qpc_hz = b->config.qpc_hz;
    uint64_t best_diff = UINT64_MAX;
    uint64_t best_hz = 0;
    uint32_t best_idx = UINT32_MAX;

    memset(r, 0, sizeof(*r));
    r->magic = AGXW_G17_CLOCK_MAGIC;
    r->version = AGXW_G17_CLOCK_VERSION;
    r->bytes = (uint32_t)sizeof(*r);
    r->counter_hz = hz;
    r->qpc_hz = qpc_hz;
    r->best_window = UINT32_MAX;
    for (uint32_t i = 0; i < AGXW_G17_CLOCK_WINDOWS; i++)
        r->windows[i] = b->config.counter_windows[i];

    if (hz == 0u || (hz % 1000000u) != 0u)
    {
        r->check = AGXW_G17_CLOCK_UNSUPPORTED;
        return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, hz);
    }
    uint64_t tpu = hz / 1000000u;
    if (tpu == 0u || tpu > AGXW_G17_COUNTER_MAX_TICKS_PER_US)
    {
        r->check = AGXW_G17_CLOCK_UNSUPPORTED;
        return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, hz);
    }
    if (qpc_hz != 0u)
    {
        for (uint32_t i = 0; i < AGXW_G17_CLOCK_WINDOWS; i++)
        {
            uint64_t ct = r->windows[i].counter_ticks;
            uint64_t qt = r->windows[i].qpc_ticks;
            if (ct == 0u || qt == 0u)
                continue;
            /* Avoid overflow: (ct * qpc_hz) / qt via quotient+remainder */
            uint64_t meas = (ct / qt) * qpc_hz + ((ct % qt) * qpc_hz) / qt;
            uint64_t diff = meas > hz ? meas - hz : hz - meas;
            if (diff < best_diff)
            {
                best_diff = diff;
                best_hz = meas;
                best_idx = i;
            }
        }
        r->measured_hz = best_hz;
        r->best_window = best_idx;
        if (best_idx == UINT32_MAX)
        {
            r->check = AGXW_G17_CLOCK_NOT_MEASURED;
            return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, 0);
        }
        if (best_hz < hz / 2u || best_hz > hz * 2u)
        {
            r->check = AGXW_G17_CLOCK_MISMATCH;
            return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, best_hz);
        }
    }
    r->ticks_per_us = (uint32_t)tpu;
    r->check = AGXW_G17_CLOCK_OK;
    b->ticks_per_us = (uint32_t)tpu;
    return 0;
}

/* ---- VA reservation & mapping helpers ---------------------------------------------- */

uint64_t agxw_g15_boot_reserve_fw_va(struct agxw_g15_boot_state *s, uint64_t bytes)
{
    uint64_t aligned = (bytes + PAGE - 1u) & ~(PAGE - 1u);
    uint64_t va;
    if (s == NULL || aligned == 0u || aligned + PAGE > HOST_ALLOC_END - s->fw_next)
        return 0;
    va = s->fw_next;
    s->fw_next += aligned + PAGE; /* 1 unmapped guard page between objects */
    return va;
}

uint64_t agxw_g15_boot_reserve_lower_va(struct agxw_g15_boot_state *s, uint64_t bytes)
{
    uint64_t aligned = (bytes + PAGE - 1u) & ~(PAGE - 1u);
    uint64_t va;
    if (s == NULL || aligned == 0u || aligned + PAGE > LOWER_WORK_END - s->lower_next)
        return 0;
    va = s->lower_next;
    s->lower_next += aligned + PAGE;
    return va;
}

int agxw_g15_boot_map_fw(struct agxw_g17_boot *b, uint64_t va, uint64_t physical,
                         uint32_t pages, uint32_t prot_class)
{
    uint64_t pa_list[AGXW_G17_MAX_OBJECT_PAGES];
    struct ntasi_agx_uat_prot prot = g15_prot(prot_class);
    uint32_t done = 0;

    if (b == NULL || pages == 0u || (va & (PAGE - 1u)) != 0u || (physical & (PAGE - 1u)) != 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    while (done < pages)
    {
        uint32_t chunk = pages - done;
        if (chunk > AGXW_G17_MAX_OBJECT_PAGES)
            chunk = AGXW_G17_MAX_OBJECT_PAGES;
        for (uint32_t i = 0; i < chunk; i++)
            pa_list[i] = physical + (uint64_t)(done + i) * PAGE;
        int st = agxw_kernel_uat_map_pages(&b->mapper, va + (uint64_t)done * PAGE,
                                           pa_list, chunk, &prot,
                                           b->journal, AGXW_G17_MAX_OBJECT_PAGES);
        if (st != AGXW_KERNEL_UAT_OK)
        {
            b->trace.uat_status = st;
            return AGXW_G17_BOOT_ERR_UAT;
        }
        done += chunk;
    }
    return 0;
}

int agxw_g15_boot_map_lower(struct agxw_g17_boot *b, uint64_t va, uint64_t physical,
                            uint32_t pages)
{
    uint64_t pa_list[AGXW_G17_MAX_OBJECT_PAGES];
    uint32_t done = 0;

    if (b == NULL || pages == 0u || (va & (PAGE - 1u)) != 0u || (physical & (PAGE - 1u)) != 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    while (done < pages)
    {
        uint32_t chunk = pages - done;
        if (chunk > AGXW_G17_MAX_OBJECT_PAGES)
            chunk = AGXW_G17_MAX_OBJECT_PAGES;
        for (uint32_t i = 0; i < chunk; i++)
            pa_list[i] = physical + (uint64_t)(done + i) * PAGE;
        int st = agxw_kernel_uat_map_pages(&b->mapper, va + (uint64_t)done * PAGE,
                                           pa_list, chunk, &g15_prot_lower,
                                           b->journal, AGXW_G17_MAX_OBJECT_PAGES);
        if (st != AGXW_KERNEL_UAT_OK)
        {
            b->trace.uat_status = st;
            return AGXW_G17_BOOT_ERR_UAT;
        }
        done += chunk;
    }
    return 0;
}

static int alloc_fw_obj(struct agxw_g17_boot *b, struct agxw_g15_boot_state *s,
                        uint32_t tag_id, uint32_t bytes, uint32_t prot_class,
                        uint64_t lower_va, struct agxw_g15_fw_obj *out)
{
    uint32_t pages = (uint32_t)(((uint64_t)bytes + PAGE - 1u) / PAGE);
    if (pages == 0u || pages > AGXW_G17_MAX_OBJECT_PAGES)
        return AGXW_G17_BOOT_ERR_GRAPH;
    memset(out, 0, sizeof(*out));
    if (b->config.graph_ops.allocate(b->config.graph_ops.context, tag_id, pages, &out->buf) != 0 ||
        out->buf.cpu == NULL || out->buf.pages == NULL || out->buf.page_count != pages)
        return AGXW_G17_BOOT_ERR_GRAPH;
    memset(out->buf.cpu, 0, (size_t)pages * (size_t)PAGE);
    out->bytes = bytes;
    out->va = agxw_g15_boot_reserve_fw_va(s, (uint64_t)pages * PAGE);
    if (out->va == 0u)
        return AGXW_G17_BOOT_ERR_UAT;
    if (agxw_g15_boot_map_fw(b, out->va, out->buf.pages[0], pages, prot_class) != 0)
        return AGXW_G17_BOOT_ERR_UAT;
    if (lower_va != 0u)
    {
        if (agxw_g15_boot_map_lower(b, lower_va, out->buf.pages[0], pages) != 0)
            return AGXW_G17_BOOT_ERR_UAT;
        out->lower_va = lower_va;
    }
    out->mapped = 1u;
    return 0;
}

/* ---- PMGR power transitions -------------------------------------------------------- */

static int pmgr_set(struct agxw_g17_boot *b, uint32_t reg, uint32_t target, uint32_t *before_out,
                    uint32_t *after_out)
{
    uint32_t v = hw_r32(b, AGXW_G17_WINDOW_SGX, reg);
    uint64_t start = ticks(b);
    uint64_t iters = 0;

    if (before_out != NULL)
        *before_out = v;
    hw_w32(b, AGXW_G17_WINDOW_SGX, reg, (v & ~PMGR_TARGET_MASK) | (target & PMGR_TARGET_MASK));
    for (;;)
    {
        v = hw_r32(b, AGXW_G17_WINDOW_SGX, reg);
        if (((v >> PMGR_ACTUAL_SHIFT) & PMGR_TARGET_MASK) == target)
        {
            if (after_out != NULL)
                *after_out = v;
            return 0;
        }
        if (timed_out(b, start, WAIT_POWER_US, iters++, 500000u))
        {
            if (after_out != NULL)
                *after_out = v;
            return AGXW_G17_BOOT_ERR_POWER;
        }
        b->ops.stall_us(b->ops.context, 1u);
    }
}

/* ---- Peterson handoff lock (HANDOFF + 0x10/+0x11/+0x14) ---------------------------- */

static int handoff_lock(struct agxw_g17_boot *b)
{
    uint8_t *h = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    uint64_t start = ticks(b);
    uint64_t iters = 0;

    if (h == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    st8(h, HANDOFF_LOCK_AP, 1u);
    clean_poc(b, h + HANDOFF_LOCK_AP, 8u);
    barrier(b);
    st32(h, HANDOFF_TURN, 1u);
    clean_poc(b, h + HANDOFF_LOCK_AP, 8u);
    barrier(b);
    while (ld8(h, HANDOFF_LOCK_FW) != 0u && ld32(h, HANDOFF_TURN) == 1u)
    {
        if (timed_out(b, start, WAIT_HANDOFF_LOCK_US, iters++, 2000000u))
        {
            st8(h, HANDOFF_LOCK_AP, 0u);
            clean_poc(b, h + HANDOFF_LOCK_AP, 8u);
            barrier(b);
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        }
        b->ops.stall_us(b->ops.context, 1u);
    }
    return 0;
}

static void handoff_unlock(struct agxw_g17_boot *b)
{
    uint8_t *h = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    if (h == NULL)
        return;
    barrier(b);
    st8(h, HANDOFF_LOCK_AP, 0u);
    clean_poc(b, h + HANDOFF_LOCK_AP, 8u);
    barrier(b);
}

/* ---- Single-ASC Mailbox (role 0 = window 1) ---------------------------------------- */

static void rx_fill(struct agxw_g17_boot *b)
{
    struct agxw_g17_rx_ring *ring = &b->roles[0].rx;
    if (b->powered_off)
        return;
    if (b->ops.rx_pop != NULL)
    {
        uint64_t low = 0, high = 0;
        while (ring->count < RX_RING_CAP && b->ops.rx_pop(b->ops.context, 0u, &low, &high) != 0)
        {
            uint32_t slot = (ring->head + ring->count) % RX_RING_CAP;
            ring->payload[slot] = low;
            ring->endpoint[slot] = (uint8_t)(high & 0xffu);
            ring->count++;
        }
        barrier(b);
        return;
    }
    while (ring->count < RX_RING_CAP &&
           (hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_I2A_CONTROL) & MBOX_EMPTY) == 0u)
    {
        uint32_t slot = (ring->head + ring->count) % RX_RING_CAP;
        uint64_t low = hw_r64(b, AGXW_G17_WINDOW_GFX, ASC_I2A_RECV0);
        uint64_t high = hw_r64(b, AGXW_G17_WINDOW_GFX, ASC_I2A_RECV1);
        ring->payload[slot] = low;
        ring->endpoint[slot] = (uint8_t)(high & 0xffu);
        ring->count++;
    }
    barrier(b);
}

static int rx_pop_msg(struct agxw_g17_boot *b, uint8_t *ep, uint64_t *payload)
{
    struct agxw_g17_rx_ring *ring = &b->roles[0].rx;
    rx_fill(b);
    if (ring->count == 0u)
        return 0;
    *ep = ring->endpoint[ring->head];
    *payload = ring->payload[ring->head];
    ring->head = (ring->head + 1u) % RX_RING_CAP;
    ring->count--;
    b->trace.role[0].received++;
    return 1;
}

static int tx_send(struct agxw_g17_boot *b, uint8_t ep, uint64_t payload, uint32_t deadline_us)
{
    uint64_t start = ticks(b);
    uint64_t iters = 0;
    if (hw_off(b))
        return AGXW_G17_BOOT_ERR_STATE;
    while ((hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_A2I_CONTROL) & MBOX_FULL) != 0u)
    {
        rx_fill(b);
        if (timed_out(b, start, deadline_us, iters++, 5000000u))
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        b->ops.stall_us(b->ops.context, 2u);
    }
    barrier(b);
    hw_w64(b, AGXW_G17_WINDOW_GFX, ASC_A2I_SEND0, payload);
    hw_w64(b, AGXW_G17_WINDOW_GFX, ASC_A2I_SEND1, (uint64_t)ep);
    barrier(b);
    b->trace.role[0].sent++;
    return 0;
}

/* ---- Hardware GMMU fault bank capture (SGX +0xd800 / +0xd8c0 / +0xd8c8 << 6) ------- */

static void capture_gmmu_fault_banks(struct agxw_g17_boot *b, struct agxw_g15_boot_state *s)
{
    if (b == NULL || s == NULL || b->powered_off)
        return;
    s->first_fault_bank = 0u;
    s->first_fault_status = 0u;
    s->first_fault_addr = 0u;
    memset(s->fault_status, 0, sizeof(s->fault_status));
    memset(s->fault_addr, 0, sizeof(s->fault_addr));
    s->has_fault_snapshot = 1u;
    s->hw_busy[0] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0xc020u);
    s->hw_busy[1] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0xc120u);
    s->scs_regs[0] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x17e0u);
    s->scs_regs[1] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x107a0u);
    s->scs_regs[2] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x101d0u);
    s->scs_regs[3] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a088u);
    s->scs_regs[4] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a090u);
    s->scs_regs[5] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0xc0b0u);
    s->cdm_regs[0] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1688u);
    s->cdm_regs[1] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a420u);
    s->cdm_regs[2] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a428u);
    s->cdm_regs[3] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a430u);
    s->cdm_regs[4] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a438u);
    s->cdm_regs[5] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a440u);
    s->cdm_regs[6] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a448u);
    s->cdm_regs[7] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a450u);
    s->cdm_regs[8] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a458u);
    s->cdm_regs[9] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a510u);
    s->cdm_regs[10] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x14028u);
    s->cdm_regs[11] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a0e8u);
    s->cdm_regs[12] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0xd478u);
    s->cdm_regs[13] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0xd410u);
    s->cdm_regs[14] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a0b8u);
    s->cdm_regs[15] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0x1a0c0u);
    {
        uint32_t saved_svc = hw_r32(b, AGXW_G17_WINDOW_SGX, 0xa010u);
        uint32_t saved_dbg = hw_r32(b, AGXW_G17_WINDOW_SGX, 0xa000u);
        uint32_t ncores = (s->chip != NULL)
                              ? (s->chip->num_clusters * s->chip->cores_per_cluster)
                              : ((b->config.is_g15c == 2u) ? 20u : 40u);
        if (ncores > 40u)
            ncores = 40u;
        memset(s->usc_cdm, 0, sizeof(s->usc_cdm));
        for (uint32_t core = 0u; core < ncores; core++)
        {
            hw_w32(b, AGXW_G17_WINDOW_SGX, 0xa010u, core);
            hw_w32(b, AGXW_G17_WINDOW_SGX, 0xa000u, core);
            barrier(b);
            s->usc_cdm[core * 2u] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0xa0a8u);
            s->usc_cdm[core * 2u + 1u] = hw_r64(b, AGXW_G17_WINDOW_SGX, 0xa0b0u);
        }
        hw_w32(b, AGXW_G17_WINDOW_SGX, 0xa010u, saved_svc);
        hw_w32(b, AGXW_G17_WINDOW_SGX, 0xa000u, saved_dbg);
        barrier(b);
    }
    uint64_t saved = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_BANK);
    uint64_t cur_st = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_STATUS);
    uint64_t cur_addr = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_ADDR) << 6;
    if ((cur_st & 1u) != 0u)
    {
        s->first_fault_bank = saved;
        s->first_fault_status = cur_st;
        s->first_fault_addr = cur_addr;
    }
    /* Scan all valid GMMU fault banks for this SoC (T6031=16, T8132=8, T6030=2, T8122=1). */
    uint32_t nbanks = (s->chip != NULL && s->chip->fault_banks != 0u) ? s->chip->fault_banks : 16u;
    for (uint32_t bank = 0u; bank < nbanks; bank++)
    {
        hw_w64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_BANK, (uint64_t)bank);
        barrier(b);
        uint64_t st = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_STATUS);
        uint64_t addr = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_ADDR) << 6;
        if (bank < 4u)
        {
            s->fault_status[bank] = st;
            s->fault_addr[bank] = addr;
        }
        if ((s->first_fault_status & 1u) == 0u && (st & 1u) != 0u)
        {
            s->first_fault_bank = (uint64_t)bank;
            s->first_fault_status = st;
            s->first_fault_addr = addr;
        }
    }
    hw_w64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_BANK, saved);
    barrier(b);
}

/* ---- Receive ring draining (EVENT / LOG / KTRACE / STATISTICS) --------------------- */

static int drain_event_ring(struct agxw_g17_boot *b, struct agxw_g15_boot_state *s)
{
    uint8_t *st = (uint8_t *)s->init[AGXW_G15_ID_EVENT_STATE].buf.cpu;
    uint8_t *rg = (uint8_t *)s->init[AGXW_G15_ID_EVENT_DATA].buf.cpu;
    uint32_t prod = ld32(st, STATE_WRITE);
    uint32_t cons = ld32(st, STATE_READ);
    int err = 0;

    if (prod >= AGXW_G15_RING_SLOTS || cons >= AGXW_G15_RING_SLOTS)
        return AGXW_G17_BOOT_ERR_PROTOCOL;
    barrier(b);

    while (cons != prod)
    {
        uint32_t words[18];
        size_t base = (size_t)cons * EVENT_RECORD_SIZE;
        for (uint32_t i = 0; i < 18u; i++)
            words[i] = ld32(rg, base + (size_t)i * 4u);

        if (b->trace.reports_drained != UINT32_MAX)
            b->trace.reports_drained++;

        if (words[0] < 16u)
            s->fault_log.event_kind_counts[words[0]]++;

        if (words[0] == 1u)
        {
            /* Stage event bitmask in words[1..4] (128 bits). */
            for (uint32_t w = 0; w < 4u; w++)
                s->event_stage_bits[w] |= words[1u + w];
            /* Mirror onto boot->signalled[0] so WDDM fast-poll sees TA/FS/Compute! */
            if ((words[1u + (AGXW_G15_EVENT_TA / 32u)] & (1u << (AGXW_G15_EVENT_TA % 32u))) != 0u)
            {
                b->signalled[0] |= (UINT64_C(1) << 10);
                s->stage_events++;
            }
            if ((words[1u + (AGXW_G15_EVENT_FS / 32u)] & (1u << (AGXW_G15_EVENT_FS % 32u))) != 0u)
            {
                b->signalled[0] |= (UINT64_C(1) << 11);
                s->stage_events++;
            }
            if ((words[1u + (AGXW_G15_EVENT_COMPUTE / 32u)] & (1u << (AGXW_G15_EVENT_COMPUTE % 32u))) != 0u)
            {
                b->signalled[0] |= (UINT64_C(1) << 12);
                s->stage_events++;
                s->compute_events++;
            }
        }
        else if (words[0] == 4u || words[0] == 0u || words[0] == 8u)
        {
            /* Timeout / fault / channel error. Capture fresh hardware GMMU fault banks
             * while SGX is still powered on (supports multi-fault same-boot recovery). */
            capture_gmmu_fault_banks(b, s);
            s->error_events++;
            s->recovery_events++;
            b->trace.recovery_events++;
            memcpy(s->last_error_words, words, sizeof(words));
            err = AGXW_G17_BOOT_ERR_REPORT;
        }
        else
        {
            /* Record any unexpected/unhandled event type (e.g. GrowTVB 6/7). */
            for (uint32_t w = 0; w < 8u; w++)
                s->fault_log.last_other_words[w] = words[w];
        }

        cons = (cons + 1u) % AGXW_G15_RING_SLOTS;
        barrier(b);
        st32(st, STATE_READ, cons);
        barrier(b);
    }
    return err;
}

static void drain_aux_rings(struct agxw_g17_boot *b, struct agxw_g15_boot_state *s)
{
    /* 1. Statistics ring (256 x 0x48): detect type 0x16 recovery stats and consume all. */
    {
        uint8_t *st = (uint8_t *)s->init[AGXW_G15_ID_STATISTICS_STATE].buf.cpu;
        uint8_t *rg = (uint8_t *)s->init[AGXW_G15_ID_STATISTICS_DATA].buf.cpu;
        uint32_t prod = ld32(st, STATE_WRITE);
        uint32_t cons = ld32(st, STATE_READ);
        if (prod < AGXW_G15_RING_SLOTS && cons < AGXW_G15_RING_SLOTS && cons != prod)
        {
            barrier(b);
            while (cons != prod)
            {
                size_t base = (size_t)cons * EVENT_RECORD_SIZE;
                uint32_t kind = ld32(rg, base);
                if (kind == 0x1cu || kind == 0x0bu)
                {
                    /* Power-state stats record: state index at +0x20. */
                    uint32_t idx = ld32(rg, base + 0x20u);
                    uint32_t top_st = (s->chip != NULL) ? s->chip->top_state : G15C_TOP_STATE;
                    if (idx > 0u && idx <= top_st)
                    {
                        s->last_stats_pstate = idx;
                        s->has_stats_pstate = 1u;
                        b->perf.updates++;
                        b->perf.last_state = idx;
                    }
                }
                else if (kind == 0x16u)
                {
                    s->recovery_events++;
                    b->trace.recovery_events++;
                }
                cons = (cons + 1u) % AGXW_G15_RING_SLOTS;
            }
            barrier(b);
            st32(st, STATE_READ, cons);
            barrier(b);
        }
    }
    /* 2. Log rings (9 sub-rings, 0x30 state stride each): consume so firmware never stalls. */
    {
        uint8_t *st = (uint8_t *)s->init[AGXW_G15_ID_LOG_STATE].buf.cpu;
        for (uint32_t i = 0; i < LOG_SUBRINGS; i++)
        {
            size_t off = (size_t)i * LOG_STATE_STRIDE;
            uint32_t prod = ld32(st, off + STATE_WRITE);
            uint32_t cons = ld32(st, off + STATE_READ);
            if (prod < LOG_SUBRING_SLOTS && cons < LOG_SUBRING_SLOTS && cons != prod)
            {
                barrier(b);
                st32(st, off + STATE_READ, prod);
                barrier(b);
            }
        }
    }
    /* 3. KTrace ring: consume if firmware emits anything. */
    {
        uint8_t *st = (uint8_t *)s->init[AGXW_G15_ID_KTRACE_STATE].buf.cpu;
        uint32_t prod = ld32(st, STATE_WRITE);
        uint32_t cons = ld32(st, STATE_READ);
        if (prod < AGXW_G15_RING_SLOTS && cons < AGXW_G15_RING_SLOTS && cons != prod)
        {
            barrier(b);
            st32(st, STATE_READ, prod);
            barrier(b);
        }
    }
}

/* ---- RTKit message pump (both boot & runtime) -------------------------------------- */

static int pump_mailbox(struct agxw_g17_boot *b, struct agxw_g15_boot_state *s, int in_boot)
{
    uint8_t ep = 0;
    uint64_t msg = 0;
    uint32_t deadline = in_boot ? WAIT_TX_BOOT_US : WAIT_TX_RUN_US;

    while (rx_pop_msg(b, &ep, &msg))
    {
        if (ep == EP_MGMT)
        {
            uint32_t type = MGMT_TYPE(msg);
            if (type == MGMT_HELLO)
            {
                uint32_t min_v = (uint32_t)(msg & 0xffffu);
                uint32_t max_v = (uint32_t)((msg >> 16) & 0xffffu);
                b->trace.role[0].hello = msg;
                b->trace.role[0].version = RTKIT_VERSION;
                if (min_v > RTKIT_VERSION || max_v < RTKIT_VERSION)
                    return AGXW_G17_BOOT_ERR_PROTOCOL;
                uint64_t reply = ((uint64_t)MGMT_HELLO_REPLY << 52) |
                                 ((uint64_t)RTKIT_VERSION << 16) | (uint64_t)RTKIT_VERSION;
                int st = tx_send(b, EP_MGMT, reply, deadline);
                if (st != 0)
                    return st;
                b->roles[0].hello_done = 1u;
            }
            else if (type == MGMT_EPMAP)
            {
                uint32_t base = (uint32_t)((msg >> 32) & 0x7u);
                uint32_t bitmap = (uint32_t)(msg & 0xffffffffu);
                uint64_t done_bit = (msg >> 51) & 1u;
                b->trace.role[0].epmap_messages++;
                b->roles[0].endpoints[base] |= bitmap;
                b->trace.role[0].endpoint_bitmap[base] |= bitmap;
                uint64_t reply = ((uint64_t)MGMT_EPMAP_REPLY << 52) |
                                 ((uint64_t)base << 32) |
                                 (done_bit != 0u ? (UINT64_C(1) << 51) : UINT64_C(1));
                int st = tx_send(b, EP_MGMT, reply, deadline);
                if (st != 0)
                    return st;
                /* Only send STARTEP AFTER final EPMAP_REPLY (done_bit != 0) so
                 * firmware exits pre-EPMAP handler 0x4be80 into main handler 0x4bcb4. */
                if (done_bit != 0u)
                {
                    b->roles[0].epmap_done = 1u;
                    if ((b->roles[0].endpoints[0] & (1u << EP_CRASHLOG)) != 0u &&
                        (b->trace.role[0].started_system_endpoints & (1u << EP_CRASHLOG)) == 0u)
                    {
                        uint64_t start_ep1 = ((uint64_t)MGMT_STARTEP << 52) |
                                             ((uint64_t)EP_CRASHLOG << 32) |
                                             MGMT_STARTEP_FLAG_START;
                        st = tx_send(b, EP_MGMT, start_ep1, deadline);
                        if (st != 0)
                            return st;
                        b->trace.role[0].started_system_endpoints |= (1u << EP_CRASHLOG);
                    }
                }
            }
            else if (type == MGMT_AP_PWR)
            {
                b->trace.role[0].ap_power = (uint32_t)(msg & 0xffffu);
                b->roles[0].ap_ack = 1u;
            }
            else if (type == MGMT_IOP_PWR_ACK)
            {
                b->trace.role[0].iop_power = (uint32_t)(msg & 0xffffu);
                b->roles[0].iop_ack = 1u;
            }
            else
            {
                b->trace.role[0].unexpected++;
                b->trace.role[0].last_unexpected = msg;
                b->trace.role[0].last_unexpected_endpoint = ep;
            }
        }
        else if (ep == EP_CRASHLOG)
        {
            uint32_t req_type = (uint32_t)((msg >> 52) & 0xfu);
            if (req_type == 1u && !s->crashlog_echoed)
            {
                /* COPROC_PLACES_BUFFERS: echo firmware's __DATA_SHARED_RO request unchanged. */
                b->trace.role[0].crashlog_request = msg;
                b->trace.role[0].crashlog_matches_view = 1u;
                int st = tx_send(b, EP_CRASHLOG, msg, deadline);
                if (st != 0)
                    return st;
                b->roles[0].crashlog_set = 1u;
                s->crashlog_echoed = 1u;
            }
            else
            {
                /* Unexpected crashlog traffic = firmware crashed! Capture the
                 * __DATA_SHARED_RO RTKit crashlog into report_log for offline diagnosis. */
                if (b->config.g15c_shared_ro.cpu != NULL && b->config.g15c_shared_ro.size > 0u)
                {
                    size_t copy_n = (size_t)b->config.g15c_shared_ro.size;
                    volatile const uint32_t *src =
                        (volatile const uint32_t *)b->config.g15c_shared_ro.cpu;
                    uint32_t *dst = (uint32_t *)&b->report_log;
                    if (copy_n > sizeof(b->report_log))
                        copy_n = sizeof(b->report_log);
                    for (size_t i = 0; i < (copy_n >> 2); i++)
                        dst[i] = src[i];
                }
                b->roles[0].crashed = 1u;
                b->trace.role[0].crashed = 1u;
                b->trace.role[0].last_unexpected = msg;
                b->trace.role[0].last_unexpected_endpoint = ep;
                return AGXW_G17_BOOT_ERR_CRASHED;
            }
        }
        else if (ep == EP_SYSLOG || ep == EP_IOREPORT || ep == EP_OSLOG || ep == EP_DEBUG)
        {
            /* Acknowledge system endpoint requests cleanly if any appear. */
            if (ep == EP_SYSLOG)
                b->trace.role[0].syslog_logs++;
            else if (ep == EP_OSLOG)
                b->trace.role[0].oslog_logs++;
            uint32_t req_type = (uint32_t)((msg >> 52) & 0xfu);
            if (req_type == 1u)
            {
                int st = tx_send(b, ep, msg, deadline);
                if (st != 0)
                    return st;
            }
        }
        else if (ep == EP_FIRMWARE)
        {
            if (msg == EP_RING_SERVICE)
            {
                /* Normal ring-service wake; caller drains rings immediately after. */
            }
            else
            {
                if (b->trace.role[0].app_count < AGXW_G17_TRACE_APP_MESSAGES)
                {
                    uint32_t idx = b->trace.role[0].app_count++;
                    b->trace.role[0].app[idx] = msg;
                    b->trace.role[0].app_endpoint[idx] = ep;
                }
            }
        }
        else
        {
            b->trace.role[0].unexpected++;
            b->trace.role[0].last_unexpected = msg;
            b->trace.role[0].last_unexpected_endpoint = ep;
        }
    }
    return 0;
}

/* ---- Encode 31 InitData objects for 26B123 single-ASC GPUs (T6031/T8122/T6030/T8132) - */

static void encode_channel_desc_tx(uint8_t *out, uint64_t state_va, uint64_t ring_va,
                                   uint8_t ring_header, int is_control)
{
    uint64_t comp_off = ring_header != 0u ? 8u : 0x10u;
    uint64_t hdr = (ring_header != 0u && !is_control) ? 8u : 0u;
    put64u(out, 0x00u, state_va);
    put64u(out, 0x08u, state_va + comp_off);
    put64u(out, 0x10u, hdr != 0u ? ring_va : (state_va + 0x20u));
    put64u(out, 0x18u, ring_va + hdr);
}

static void encode_cs_or_afr(uint8_t *out, size_t base)
{
    /* 0x148-byte CS/AFR table: top, top, u32[16] freq, u32[16][2] core_mv, u32[16][2] sram_mv */
    put32u(out, base + 0x00u, G15C_CSAFR_TOP);
    put32u(out, base + 0x04u, G15C_CSAFR_TOP);
    for (uint32_t k = 0; k < G15C_CSAFR_COUNT; k++)
    {
        put32u(out, base + 0x08u + (size_t)k * 4u, g15c_csafr_freq[k]);
        put32u(out, base + 0x48u + (size_t)k * 8u, g15c_csafr_mv[k]);
        put32u(out, base + 0x48u + (size_t)k * 8u + 4u, g15c_csafr_mv[k]);
        put32u(out, base + 0xc8u + (size_t)k * 8u, g15c_csafr_sram_mv[k]);
        put32u(out, base + 0xc8u + (size_t)k * 8u + 4u, g15c_csafr_sram_mv[k]);
    }
}

static int encode_initdata(struct agxw_g17_boot *b, struct agxw_g15_boot_state *s,
                           const struct g15_iomap_desc *iomaps, size_t iomap_count,
                           const uint64_t *iomap_vas)
{
    const struct agxw_g15_chip_spec *chip = s->chip;
    const uint32_t is_27_3 =
        (b->config.fw_v27_3 != 0u) ||
        (agxw_g17_fw_text_is_v27_3(b->config.g15c_text.cpu, b->config.g15c_text.size) != 0u);
    const size_t s273 = is_27_3 != 0u ? 4u : 0u;

    /* 1. ROOT (0xc8 bytes) */
    {
        uint8_t *root = (uint8_t *)s->init[AGXW_G15_ID_ROOT].buf.cpu;
        uint64_t root_magic = chip->root_magic;
        if (is_27_3 != 0u)
        {
            /* macOS 27.3 (26C60/26C62, RTKit-3514.60.8):
             * G16G (0x0c8a836f039204b8) -> 0x0c8a836f039804b8 (+0x60000);
             * G15C/G15S/G15G -> +0x40000 (0x049a / 0x0398). */
            root_magic += (root_magic == UINT64_C(0x0c8a836f039204b8))
                              ? UINT64_C(0x0000000000060000)
                              : UINT64_C(0x0000000000040000);
        }
        put64u(root, 0x00u, root_magic);
        put64u(root, 0x08u, s->init[AGXW_G15_ID_BRN].va);
        put64u(root, 0x18u, s->init[AGXW_G15_ID_RUNTIME].va);
        put64u(root, 0x20u, s->init[AGXW_G15_ID_GLOBALS].va);
        put64u(root, 0x28u, UINT64_C(1) << 32); /* +0x2c == 1 (checked non-zero at 0x32d38) */
        put32u(root, 0x30u, 0x030e4000u);
        static const struct {
            uint8_t shift;
            uint16_t count;
        } levels[3] = {{36u, 64u}, {25u, 2048u}, {14u, 2048u}};
        for (uint32_t i = 0; i < 3u; i++)
        {
            size_t at = 0x34u + (size_t)i * 0x20u;
            root[at + 0] = 8u;
            root[at + 1] = 14u;
            root[at + 2] = 14u;
            root[at + 3] = levels[i].shift;
            root[at + 4] = (uint8_t)(levels[i].count & 0xffu);
            root[at + 5] = (uint8_t)(levels[i].count >> 8);
            root[at + 6] = 0u;
            root[at + 7] = 0x40u;
            put64u(root, at + 0x08u, 1u);
            put64u(root, at + 0x10u, PA_MASK);
            put64u(root, at + 0x18u, ((uint64_t)levels[i].count - 1u) << levels[i].shift);
        }
        put64u(root, 0xa8u, s->init[AGXW_G15_ID_CONTROL].va);
        put64u(root, 0xb0u, s->init[AGXW_G15_ID_FIRMWARE_DATA].va);
        put64u(root, 0xb8u, s->init[AGXW_G15_ID_POWER].va);
        put64u(root, 0xc0u, s->init[AGXW_G15_ID_DYNAMIC].va);
    }

    /* 2. RUNTIME (0x4b8 bytes) */
    {
        uint8_t *rt = (uint8_t *)s->init[AGXW_G15_ID_RUNTIME].buf.cpu;
        put64u(rt, 0x000u, s->init[AGXW_G15_ID_MAIN].va);
        if (chip->tx_ring_header != 0u)
            put64u(rt, 0x008u, s->init[AGXW_G15_ID_TIMER].va);
        put64u(rt, 0x010u, s->init[AGXW_G15_ID_TIMER].va);
        put64u(rt, 0x018u, s->devctl_gen.va); /* Host DevCtl generation / scratch pointer */
        for (uint32_t i = 0; i < AGXW_G15_SUBMIT_CHANNELS; i++)
            encode_channel_desc_tx(rt + 0x020u + (size_t)i * 0x20u,
                                   s->ch_state[i].va, s->ch_ring[i].va,
                                   chip->tx_ring_header, 0);
        encode_channel_desc_tx(rt + 0x1a0u,
                               s->init[AGXW_G15_ID_DEVCTRL_STATE].va,
                               s->init[AGXW_G15_ID_DEVCTRL_RING].va,
                               chip->tx_ring_header, 1);
        put64u(rt, 0x1c0u, s->init[AGXW_G15_ID_EVENT_STATE].va);
        put64u(rt, 0x1c8u, s->init[AGXW_G15_ID_EVENT_DATA].va);
        put64u(rt, 0x1d0u, s->init[AGXW_G15_ID_LOG_STATE].va);
        put64u(rt, 0x1d8u, s->init[AGXW_G15_ID_LOG_ENTRIES].va);
        put64u(rt, 0x1e0u, s->init[AGXW_G15_ID_KTRACE_STATE].va);
        put64u(rt, 0x1e8u, s->init[AGXW_G15_ID_KTRACE_DATA].va);
        put64u(rt, 0x1f0u, s->init[AGXW_G15_ID_STATISTICS_STATE].va);
        put64u(rt, 0x1f8u, s->init[AGXW_G15_ID_STATISTICS_DATA].va);
        put64u(rt, 0x200u, s->init[AGXW_G15_ID_LOG_DATA].va);
        put32u(rt, 0x250u, 1u);
        put64u(rt, 0x254u, s->init[AGXW_G15_ID_ACTIVITY_TILER].va);
        put64u(rt, 0x25cu, s->init[AGXW_G15_ID_ACTIVITY_FRAGMENT].va);
        put64u(rt, 0x264u, s->init[AGXW_G15_ID_ACTIVITY_COMPUTE].va);
        put64u(rt, 0x26cu, s->init[AGXW_G15_ID_ACTIVITY_RECOVERY].va);
        put64u(rt, 0x2c8u, s->init[AGXW_G15_ID_RETENTION].va); /* Retention::Runtime(0x2c8) */
        put64u(rt, 0x2d0u, LOWER_BOOTSTRAP + 0x8000u);
        put64u(rt, 0x2d8u, s->init[AGXW_G15_ID_PARAMETER].va);
        put64u(rt, 0x2e0u, LOWER_BOOTSTRAP);
        put64u(rt, 0x2e8u, s->init[AGXW_G15_ID_UMA].va);
        put32u(rt, 0x2f8u, 4u);
        put64u(rt, 0x479u, s->init[AGXW_G15_ID_POWER_PERFORMANCE].va); /* unaligned u64 */
    }

    /* 3. FIRMWARE_DATA (0xedd0 bytes) & ACTIVITY_FRAGMENT */
    {
        uint8_t *fw = (uint8_t *)s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu;
        put64u(fw, FWDATA_FWCTL, s->init[AGXW_G15_ID_FWCTL].va);
        put64u(fw, FWDATA_FWCTL + 8u, s->init[AGXW_G15_ID_FWCTL].va + 0x40u);
        put32u(fw, FWDATA_SCHEDULER, 1u);

        uint8_t *af = (uint8_t *)s->init[AGXW_G15_ID_ACTIVITY_FRAGMENT].buf.cpu;
        put32u(af, 0xc18u, 0xffffffffu);
        put32u(af, 0xc30u, 0xffffffffu);
    }

    if (chip->is_t6031_legacy != 0u)
    {
        const int is_g15s = (chip->chip_id == 0x6030u);

        /* 4. GLOBALS (0x1260 bytes; G15C/G15S 26B123 exact verified layout) */
        {
            uint8_t *g = (uint8_t *)s->init[AGXW_G15_ID_GLOBALS].buf.cpu;
            uint32_t top100 = G15C_TOP_STATE * 100u;

            put32u(g, 0x024u, 3000u);
            put32u(g, 0x038u, 1u);       /* 26B123 inserted word */
            put32u(g, 0x074u, 1u);       /* COMMAND_SUBMISSION */
            put32u(g, 0x07cu, is_g15s ? 40000u : 116739u); /* J514s (40 W) vs J516c (116.7 W) max_power_mw */
            /* Start with full S8 (800) ceiling; agxw_g15_boot_set_effort scales dynamically. */
            put32u(g, 0x08cu, top100);
            put32u(g, 0x090u, top100);
            put32u(g, 0x09cu, top100);
            s->pstate_cap = top100;
            put32u(g, 0x7f0u, 1u);
            /* Raise 3D (DM1, 0x99c) and TA (DM0, 0x9a0) progress_check_interval on both
             * G15C and G15S from 40 ms / 10 ms (80 ms / 20 ms 2-tick kill) to 1500 ms /
             * 1000 ms (3.0 s / 2.0 s 2-tick kill) so heavy ray-traced / CAD frames
             * (e.g. GTA VI 640x368 RT/volumetric passes ~81-87 ms and 768x768 shadow TA
             * passes ~22 ms) are not prematurely killed by TimeoutMsg (0x70/0x71) while
             * genuine hangs still trigger Phase 1 in-place recovery well inside 17.6 s
             * 0x9d0/0x9dc and 30 s NEXT_RENDER_TIMEOUT_US. */
            put32u(g, 0x99cu, 1500u);
            put32u(g, 0x9a0u, 1000u);
            /* Raise compute progress_check_interval_cl from 250 ms (500 ms 2-tick kill)
             * to 1500 ms (3.0 s 2-tick kill) so heavy outdoor Gen1 RT / multi-dispatch
             * compute batches are not killed prematurely while genuine infinite loops
             * still trigger Phase 1 in-place recovery strictly inside 20 s handoff and
             * 30 s COMPUTE_TIMEOUT_US. */
            put32u(g, 0x9a4u, 1500u);
            /* Core / Fender idle-off timers (40 ms core-on, 2 ms fender; avoids 2 ms power-cycling
             * between frames while preserving the same 42 ms total idle window). */
            put32u(g, 0x9bcu, 40u);
            put32u(g, 0x9c0u, 2u);
            put32u(g, 0x9c4u, 5u);
            /* Firmware DM2 (compute) & DM1/DM0 (fragment/tiler) progress-watchdog thresholds:
             * Keep G15C at 4000/4400/4400 for heavy 4.5s-9.2s BVH/RT/FSR warmup passes.
             * On G15S (T6030), 4400 at 0x9d0/0x9dc exceeded both AGXW_G15_HANG_HANDOFF_MS (20s)
             * and NEXT_RENDER_TIMEOUT_US (30s) on a silent TA hang, leaving FWDATA_PHASE==0
             * so in-place recovery failed and AgxwG17rLose() powered off the GPU until reboot;
             * use 1500/1600 (2x G14/Linux 750/800) and 150 at 0x9dc (3x macOS/G14/G16X/G17 50)
             * so genuine G15S hangs enter Phase 1 in-place recovery before 20 s. */
            put32u(g, 0x9ccu, is_g15s ? 1500u : 4000u);
            put32u(g, 0x9d0u, is_g15s ? 1600u : 4400u);
            put32u(g, 0x9dcu, is_g15s ? 150u : 4400u);
            /* +0xa05..+0x1215 left zeroed (G15C 4-cluster / G15S 2-cluster tables; NEVER write G16G +0xe0c!). */
            /* Unaligned soft-fault word (+0x1235 / +0x0e2d = 3) and companion policy word
             * (+0x1239 / +0x0e31 = 1), matching Linux g16/fw/initdata.rs:499,535. */
            put32u(g, chip->globals_soft_fault_off, 3u);
            if (chip->globals_extra_off != 0u)
                put32u(g, chip->globals_extra_off, 1u);
        }

        /* 5. MAIN (0x2790 bytes; HwData + 60-slot IO map + J516c/J514s DVFS/CS/AFR) */
        {
            uint8_t *m = (uint8_t *)s->init[AGXW_G15_ID_MAIN].buf.cpu;
            put64u(m, 0x028u, HOST_END); /* timestamp arena / upper bound */

            /* Verified T6031 (25) / T6030 (22 + slot 20 AFR) IO-map slots at +0x640 (stride 0x28). */
            for (size_t i = 0; i < iomap_count; i++)
            {
                size_t at = 0x640u + (size_t)iomaps[i].slot * 0x28u;
                put64u(m, at + 0x00u, iomaps[i].pa);
                put64u(m, at + 0x08u, iomap_vas[i]);
                put32u(m, at + 0x10u, iomaps[i].length);
                put32u(m, at + 0x14u, iomaps[i].requested);
                put64u(m, at + 0x18u, iomaps[i].tag);
                put32u(m, at + 0x20u, iomaps[i].mode);
            }
            for (uint32_t slot = 0u; slot < 60u; slot++)
            {
                if ((chip->empty_loader_modes & (UINT64_C(1) << slot)) != 0u)
                {
                    size_t at = 0x640u + (size_t)slot * 0x28u;
                    if (ld64(m, at) == 0u)
                        put32u(m, at + 0x20u, 2u);
                }
            }

            /* +0xfa0 = 0 (use slot 37 + 0x14000 fallback retention), +0xfa8 = 0x8000 coredump size. */
            put64u(m, 0xfa0u, 0u);
            put64u(m, 0xfa8u, LOG_BUFFER_SIZE);

            /* Scalars & flags (26B123 remapped offsets verified at 0x32da4..0x32f04). */
            put32u(m, 0xfc0u, 1u);
            put32u(m, 0xfc4u, 1u);     /* progress_recovery = 1 */
            put32u(m, 0xfd8u, 1u);
            put32u(m, 0xfecu, 24000u); /* AIC timer base kHz */
            put32u(m, 0xff0u, 1u);
            put32u(m, 0xff4u, 8u);     /* power sample period ms */
            put32u(m, 0xffcu, 1u);
            if (!is_g15s)
            {
                /* T6031 G15C power-up topology (Linux G15C_26B123 0xf24/0xf88/0xfc0 + 0x11c):
                 * 40 cores + 8-MCC bitmask (0xff) matching slot 3's 8 MCC banks. */
                put64u(m, 0x1040u, UINT64_C(4));
                put32u(m, 0x10a4u, 40u);
                put64u(m, 0x10a8u, UINT64_C(0xff));
                put32u(m, 0x10dcu, 40u);
            }
            else
            {
                /* T6030 G15S 2-cluster topology (chip->main_core_slots = 20,
                 * power_up_topology = None): +0x1040 = 4, +0x10dc = main_core_slots. */
                put64u(m, 0x1040u,
                       chip->main_core_slots != 0u ? UINT64_C(4)
                                                   : UINT64_C(0x0000000607002004));
                put32u(m, 0x10dcu,
                       chip->main_core_slots != 0u ? chip->main_core_slots
                                                   : G15C_DVFS_COUNT);
            }
            put32u(m, 0x10e0u, G15C_TOP_STATE);  /* top_pstate = 8 */

            /* Primary DVFS Table A (+0x10e4..+0x1b64, 16 states x 16 lanes). */
            for (uint32_t k = 0; k < G15C_DVFS_COUNT; k++)
            {
                put32u(m, 0x10e4u + (size_t)k * 4u, g15c_freq_a[k]);
                put32u(m, 0x1924u + (size_t)k * 4u, g15c_freq_b[k]);
                put32u(m, 0x1964u + (size_t)k * 4u, g15c_rel_power[k]);
                put32u(m, 0x1ae4u + (size_t)k * 4u, g15c_primary_idx[k]);
                put32u(m, 0x1b24u + (size_t)k * 4u, g15c_secondary_idx[k]);
                for (uint32_t lane = 0; lane < 16u; lane++)
                {
                    uint32_t c = lane < 4u ? lane : 0u;
                    uint32_t core_mv = is_g15s ? g15s_core_mv[k] : g15c_core_mv[k][c];
                    uint32_t sram_mv = is_g15s ? g15s_sram_mv[k] : g15c_sram_mv[k][c];
                    put32u(m, 0x1124u + ((size_t)k * 16u + lane) * 4u, core_mv);
                    put32u(m, 0x1524u + ((size_t)k * 16u + lane) * 4u, sram_mv);
                }
            }

            encode_cs_or_afr(m, 0x1b64u);
            encode_cs_or_afr(m, 0x1cacu);

            put32u(m, 0x1df4u, G15C_TOP_STATE);
            for (uint32_t k = 0; k < G15C_DVFS_COUNT; k++)
            {
                put32u(m, 0x1dfcu + (size_t)k * 4u, g15c_freq_b[k]);
                for (uint32_t lane = 0; lane < 16u; lane++)
                {
                    uint32_t c = lane < 4u ? lane : 0u;
                    uint32_t core_mv = is_g15s ? g15s_core_mv[k] : g15c_core_mv[k][c];
                    uint32_t sram_mv = is_g15s ? g15s_sram_mv[k] : g15c_sram_mv[k][c];
                    put32u(m, 0x1e3cu + ((size_t)k * 16u + lane) * 4u, core_mv);
                    put32u(m, 0x223cu + ((size_t)k * 16u + lane) * 4u, sram_mv);
                }
            }

            /* Tail scalars (+0x2660..+0x2786); CRITICAL: +0x267c/+0x2684 MUST stay 0! */
            put32u(m, 0x2660u, 5u);
            put32u(m, 0x2664u, 6u);
            put32u(m, 0x2668u, 3u);
            put32u(m, 0x266cu, 7u);
            put32u(m, 0x2670u, 7u);
            put32u(m, 0x268cu, is_g15s ? (b->trace.total_cores != 0u ? b->trace.total_cores : 18u) : 40u);
            put32u(m, 0x26b8u, 1u);
            /* 26B123/26C62 G15C/G15S policy flags (shifted +4 on 27.3 for forced-idle timeout
             * at +0x2720). */
            put32u(m, 0x275cu + s273, 1u);
            put32u(m, 0x2786u + s273, 1u);
            put32u(m, 0x278au + s273, 1u);
        }

        /* 6. POWER_PERFORMANCE (0x9c68 bytes; G15C/G15S 26B123 verified layout) */
        {
            uint8_t *p = (uint8_t *)s->init[AGXW_G15_ID_POWER_PERFORMANCE].buf.cpu;
            uint32_t top100 = G15C_TOP_STATE * 100u;
            put32u(p, 0x0004u, 200000u);     /* AIC clks per 8.333 ms sample */
            put32u(p, 0x0008u, 200000u);
            put32u(p, 0x0010u, 4u);
            put32u(p, 0x0014u, 0x3f800000u); /* 1.0f */
            put32u(p, 0x002cu, G15C_TOP_STATE);
            put32u(p, 0x0030u, G15C_TOP_STATE);
            put32u(p, 0x0044u, 12u);
            put32u(p, 0x0084u, 1u);
            /* Power-up target state words (MUST be 1 or SError on wake!). */
            put32u(p, 0x009cu, 1u);
            put32u(p, 0x00a0u, 1u);
            put32u(p, 0x00a4u, 1u);
            put32u(p, 0x00a8u, 1u);
            /* Limiter A (+0xa00/+0xa04/+0xa48, ceiling read at 0x15cac): must be top100 or arbiter clamps to P1! */
            put32u(p, 0x0a00u, top100);
            put32u(p, 0x0a04u, top100);
            put32u(p, 0x0a48u, top100);
            /* Limiter 0 tuning (+0xa80..+0xb00, incl. 65536.0f anti-NaN clamp at +0xaa8 and ceiling +0xb00). */
            put32u(p, 0x0a80u, 8u);
            put32u(p, 0x0a8cu, 0x3f000000u); /* 0.5f */
            put32u(p, 0x0a94u, 0x3f000000u); /* 0.5f */
            put32u(p, 0x0a9cu, 0x3e3bd7b3u); /* 0.18344f */
            put32u(p, 0x0aa8u, 0x47800000u); /* 65536.0f clamp top */
            put32u(p, 0x0aacu, 0x3ecf2e49u); /* 0.40465f */
            put32u(p, 0x0ab8u, top100);      /* min clamp (0x25f34) */
            put32u(p, 0x0abcu, top100);      /* max clamp (0x25f4c) */
            put32u(p, 0x0ad8u, 0x10u);
            put32u(p, 0x0ae0u, 0x5dc00u);
            put32u(p, 0x0b00u, top100);      /* output ceiling (0x15d2c) */
            /* Limiter 1 (utilization P-state controller, +0xb50..+0xbd0; +0xb78 read at 0x13630/0x115bc). */
            put32u(p, 0x0b50u, 8u);
            put32u(p, 0x0b5cu, 0x3f000000u); /* 0.5f */
            put32u(p, 0x0b60u, 0x3f000000u); /* 0.5f */
            put32u(p, 0x0b64u, 0x3f000000u); /* 0.5f */
            put32u(p, 0x0b68u, 0x3f000000u); /* 0.5f */
            put32u(p, 0x0b6cu, 0x3e3bd7b3u); /* 0.18344f */
            put32u(p, 0x0b70u, 0x3e3bd7b3u); /* 0.18344f */
            put32u(p, 0x0b78u, 0x47800000u); /* 65536.0f anti-NaN clamp top */
            put32u(p, 0x0b7cu, 0x3ecf2e49u); /* 0.40465f */
            put32u(p, 0x0b80u, 0x3ecf2e49u); /* 0.40465f */
            put32u(p, 0x0b88u, 100u);        /* min pstate * 100 */
            put32u(p, 0x0b8cu, top100);      /* max pstate * 100 (800) */
            put32u(p, 0x0b90u, top100);      /* target pstate * 100 (800) */
            put32u(p, 0x0ba8u, 0x10u);
            put32u(p, 0x0bb0u, 0x5dc00u);
            put32u(p, 0x0bb8u, 0x5dc00u);
            put32u(p, 0x0bd0u, top100);      /* initial demand output (0x15cb0) */
            /* Additional anti-NaN clamps and G15C/G15S ceiling limiters.
             * G15S (2-cluster) shifts Limiter B by -0x8 and Limiters D/C/2/E + 29-sample filter by -0x408,
             * and places TEMPERATURE VA at 0x3138 + 0xa60 = 0x3b98. */
            const size_t lb_shift = is_g15s ? 0x0008u : 0u;
            const size_t pp_shift = is_g15s ? 0x0408u : 0u;
            put32u(p, 0x2200u, 0x3f800000u);            /* 1.0f divisor */
            put32u(p, 0x2220u, top100);                 /* demand floor (updated live by set_effort) */
            put32u(p, 0x22b8u - lb_shift, 0x47800000u); /* 65536.0f */
            put32u(p, 0x22c8u - lb_shift, top100);      /* Limiter B min clamp */
            put32u(p, 0x22ccu - lb_shift, top100);      /* Limiter B max clamp */
            put32u(p, 0x2310u - lb_shift, top100);      /* Limiter B output ceiling */
            put32u(p, 0x2c88u - pp_shift, top100);      /* Limiter D output ceiling */
            put32u(p, 0x2e14u - pp_shift, 0x47800000u); /* 65536.0f */
            put32u(p, 0x2e24u - pp_shift, top100);      /* Limiter C min clamp */
            put32u(p, 0x2e28u - pp_shift, top100);      /* Limiter C max clamp */
            put32u(p, 0x2e6cu - pp_shift, top100);      /* Limiter C output ceiling */
            put32u(p, 0x2f7cu - pp_shift, 8u);
            put32u(p, 0x2f88u - pp_shift, 0x3f000000u); /* 0.5f */
            put32u(p, 0x2f8cu - pp_shift, 0x3f000000u); /* 0.5f */
            put32u(p, 0x2f90u - pp_shift, 0x3f000000u); /* 0.5f */
            put32u(p, 0x2f94u - pp_shift, 0x3f000000u); /* 0.5f */
            put32u(p, 0x2fa4u - pp_shift, 0x47800000u); /* 65536.0f clamp */
            put32u(p, 0x2fb4u - pp_shift, 100u);
            put32u(p, 0x2fb8u - pp_shift, top100);
            put32u(p, 0x2fbcu - pp_shift, top100);
            put32u(p, 0x2ffcu - pp_shift, top100);      /* Limiter 2 demand output */
            put32u(p, 0x3060u - pp_shift, 0x47800000u); /* 65536.0f */
            put32u(p, 0x3070u - pp_shift, top100);      /* Limiter E min clamp */
            put32u(p, 0x3074u - pp_shift, top100);      /* Limiter E max clamp */
            put32u(p, 0x30b8u - pp_shift, top100);      /* Limiter E output ceiling */
            /* Power-sampling & 29-sample averaging filter. */
            put32u(p, 0x2decu - pp_shift, 116u);        /* 29 * 4 */
            put32u(p, 0x2df8u - pp_shift, 0x3f772c23u); /* 28.0f / 29.0f */
            put32u(p, 0x2e00u - pp_shift, 0x3d0d3dcbu); /* 1.0f / 29.0f */
            put32u(p, 0x2f50u - pp_shift, 8333u);
            put32u(p, 0x2fc4u - pp_shift, 0x46023400u); /* 8333.0f */
            put32u(p, 0x3018u - pp_shift, 8333u);       /* sample period us */
            put32u(p, 0x301cu - pp_shift, 1u);          /* sample window count */
            /* TEMPERATURE u32 VA read unconditionally: G15C +0x4bb0, G15S +0x3b98 (0x3138 + 0xa60). */
            put64u(p, is_g15s ? 0x3b98u : 0x4bb0u, s->init[AGXW_G15_ID_TEMPERATURE].va);
            /* Sensor masks (+0x2278/+0x2280, +0x4bb8/+0x4bc0 or +0x3ba0/+0x3ba8) and aon_va stay 0. */
        }
    }
    else
    {
        /* 4. GLOBALS (0xe4c bytes; Linux g16/fw/initdata.rs V26B123 / G15G / G16G) */
        {
            uint8_t *g = (uint8_t *)s->init[AGXW_G15_ID_GLOBALS].buf.cpu;
            uint32_t top100 = chip->top_state * 100u;

            put32u(g, 0x024u, 3000u);
            put32u(g, chip->globals_cmd_sub_off, 1u);
            put32u(g, 0x08cu, top100);
            put32u(g, 0x090u, top100);
            put32u(g, 0x09cu, top100);
            s->pstate_cap = top100;
            put32u(g, 0x99cu, 1500u);
            put32u(g, 0x9a0u, 1000u);
            put32u(g, 0x9a4u, 1500u);
            put32u(g, 0x9bcu, 40u);
            put32u(g, 0x9c0u, 2u);
            put32u(g, 0x9c4u, 5u);
            put32u(g, 0x9ccu, 4000u);
            put32u(g, 0x9d0u, 4400u);
            put32u(g, chip->globals_soft_fault_off, 3u);
            if (chip->globals_extra_off != 0u)
                put32u(g, chip->globals_extra_off, 1u);
        }

        /* 5. MAIN (0x2788 T8122/T8132; Linux g16/fw/initdata.rs) */
        {
            uint8_t *m = (uint8_t *)s->init[AGXW_G15_ID_MAIN].buf.cpu;
            put64u(m, 0x028u, HOST_END);

            for (size_t i = 0; i < iomap_count; i++)
            {
                size_t at = 0x640u + (size_t)iomaps[i].slot * 0x28u;
                put64u(m, at + 0x00u, iomaps[i].pa);
                put64u(m, at + 0x08u, iomap_vas[i]);
                put32u(m, at + 0x10u, iomaps[i].length);
                put32u(m, at + 0x14u, iomaps[i].requested);
                put64u(m, at + 0x18u, iomaps[i].tag);
                put64u(m, at + 0x20u, (uint64_t)iomaps[i].mode);
            }
            for (uint32_t slot = 0u; slot < 60u; slot++)
            {
                if ((chip->empty_loader_modes & (UINT64_C(1) << slot)) != 0u)
                    put64u(m, 0x640u + (size_t)slot * 0x28u + 0x20u, 2u);
            }

            put64u(m, 0xfa0u, 0u);
            put64u(m, 0xfa8u, LOG_BUFFER_SIZE);

            put32u(m, 0xfc0u, 1u);
            put32u(m, 0xfc4u, 1u);
            put32u(m, 0xfd8u, 1u);
            put32u(m, 0xfecu, 24000u);
            put32u(m, 0xff0u, 1u);
            put32u(m, 0xff4u, 8u);
            put32u(m, 0xffcu, 1u);
            put64u(m, 0x1040u,
                   chip->main_core_slots != 0u ? UINT64_C(4) : UINT64_C(0x0000000607002004));
            put32u(m, 0x10dcu,
                   chip->main_core_slots != 0u ? chip->main_core_slots : chip->dvfs_count);
            put32u(m, 0x10e0u, chip->top_state);

            for (uint32_t k = 0u; k <= chip->top_state && k < 11u; k++)
            {
                put32u(m, 0x10e4u + (size_t)k * 4u, chip->freq_a[k]);
                put32u(m, 0x1924u + (size_t)k * 4u, chip->freq_b[k]);
                for (uint32_t lane = 0u; lane < 16u; lane++)
                {
                    put32u(m, 0x1124u + ((size_t)k * 16u + lane) * 4u, chip->core_mv[k]);
                    put32u(m, 0x1524u + ((size_t)k * 16u + lane) * 4u, chip->sram_mv[k]);
                }
            }

            put32u(m, 0x2660u, chip->main_core_slots != 0u ? 5u : 4u);
            put32u(m, 0x2664u, 6u);
            put32u(m, 0x2668u, 3u);
            put32u(m, 0x266cu, 7u);
            put32u(m, 0x2670u, 7u);
            put32u(m, 0x2684u, chip->main_core_slots != 0u ? 0u : 8u);
            put32u(m, 0x268cu, chip->main_core_slots != 0u ? b->trace.total_cores : 1u);
            put32u(m, 0x26b8u, 1u);

            if (chip->is_g15s_main_policy != 0u)
            {
                put32u(m, 0x275cu + s273, 1u);
                put32u(m, 0x2786u + s273, 1u);
                put32u(m, 0x278au + s273, 1u);
            }
            else
            {
                put32u(m, 0x277eu + s273, 1u);
            }
        }

        /* 6. POWER_PERFORMANCE (0x6c48 bytes; Linux g16/fw/initdata.rs V26B123/G15G/G16G) */
        {
            static const uint32_t ceiling_offs[24] = {
                0x0a00u, 0x0a04u, 0x0a48u, 0x0ab8u, 0x0abcu, 0x0b00u,
                0x0b88u, 0x0b8cu, 0x0b90u, 0x0bd0u, 0x22c0u, 0x22c4u,
                0x2308u, 0x2220u, 0x2880u, 0x2a64u, 0x2bacu, 0x2bb0u,
                0x2bb4u, 0x2bf4u, 0x2c68u, 0x2c6cu, 0x2cb0u, 0x27aeu,
            };
            uint8_t *p = (uint8_t *)s->init[AGXW_G15_ID_POWER_PERFORMANCE].buf.cpu;
            uint32_t top100 = chip->top_state * 100u;

            put32u(p, 0x0004u, 200000u);
            put32u(p, 0x0008u, 200000u);
            put32u(p, 0x0010u, 4u);
            put32u(p, 0x0014u, 0x3f800000u);
            put32u(p, 0x002cu, chip->top_state);
            put32u(p, 0x0030u, chip->top_state);
            put32u(p, 0x009cu, 1u);
            put32u(p, 0x00a0u, 1u);
            put32u(p, 0x00a4u, 1u);
            put32u(p, 0x00a8u, 1u);
            if (chip->is_g15g_power_policy != 0u)
            {
                put32u(p, 0x2f34u, 1u);
                put32u(p, 0x6ac8u, 1u);
            }
            if (chip->power_state_bound_off != 0u)
                put32u(p, chip->power_state_bound_off, chip->dvfs_count);
            for (uint32_t i = 0u; i < 24u; i++)
                put32u(p, ceiling_offs[i], top100);
            /* Low-peak (PPM) limiter (+0xa80..+0xae0) */
            put32u(p, 0x0a80u, 8u);
            put32u(p, 0x0a8cu, 0x3f000000u);
            put32u(p, 0x0a94u, 0x3f000000u);
            put32u(p, 0x0a9cu, 0x3e3bd7b3u);
            put32u(p, 0x0aa8u, 0x47800000u);
            put32u(p, 0x0aacu, 0x3ecf2e49u);
            put32u(p, 0x0ad8u, 0x10u);
            put32u(p, 0x0ae0u, 0x5dc00u);
            /* Average-power sampling (+0x29e4..+0x2c10) */
            put32u(p, 0x29e4u, 116u);
            put32u(p, 0x29f0u, 0x3f772c23u);
            put32u(p, 0x29f8u, 0x3d0d3dcbu);
            put32u(p, 0x2b48u, 8333u);
            put32u(p, 0x2bbcu, 0x46023400u);
            put32u(p, 0x2c10u, 8333u);
            put64u(p, chip->power_temp_ptr_off, s->init[AGXW_G15_ID_TEMPERATURE].va);
        }
    }

    /* Sync every InitData object to PoC. */
    for (uint32_t i = 0; i < AGXW_G15_ID_COUNT; i++)
        (void)b->config.graph_ops.sync(b->config.graph_ops.context, &s->init[i].buf);
    for (uint32_t i = 0; i < AGXW_G15_SUBMIT_CHANNELS; i++)
    {
        (void)b->config.graph_ops.sync(b->config.graph_ops.context, &s->ch_state[i].buf);
        (void)b->config.graph_ops.sync(b->config.graph_ops.context, &s->ch_ring[i].buf);
    }
    (void)b->config.graph_ops.sync(b->config.graph_ops.context, &s->log_buffer.buf);
    (void)b->config.graph_ops.sync(b->config.graph_ops.context, &s->devctl_gen.buf);
    barrier(b);
    return 0;
}

/* ---- DevCtl batch submission ------------------------------------------------------- */

static int devctl_submit_batch(struct agxw_g17_boot *b, struct agxw_g15_boot_state *s,
                               const uint32_t *opcodes, uint32_t count, int wait_retire)
{
    uint8_t *st = (uint8_t *)s->init[AGXW_G15_ID_DEVCTRL_STATE].buf.cpu;
    uint8_t *rg = (uint8_t *)s->init[AGXW_G15_ID_DEVCTRL_RING].buf.cpu;
    uint8_t *gen_cpu = (uint8_t *)s->devctl_gen.buf.cpu;
    uint32_t prod = s->devctl_producer;
    uint32_t next;
    uint64_t start = ticks(b);
    uint64_t iters = 0;

    if (count == 0u || count > 8u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    /* Wait for prior DevCtl records to be consumed. */
    while (ld32(st, STATE_READ) != prod)
    {
        int pst = pump_mailbox(b, s, !s->boot_ready);
        if (pst != 0)
            return pst;
        (void)drain_event_ring(b, s);
        drain_aux_rings(b, s);
        if (agxw_g15_boot_halted(b))
            return AGXW_G17_BOOT_ERR_BUSY;
        if (timed_out(b, start, WAIT_DEVCTL_US, iters++, 5000000u))
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        b->ops.stall_us(b->ops.context, 20u);
    }

    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t slot = (prod + i) % AGXW_G15_RING_SLOTS;
        uint8_t *rec = rg + (size_t)slot * DEVCTL_RECORD_SIZE;
        memset(rec, 0, DEVCTL_RECORD_SIZE);
        st32(rec, 0u, opcodes[i]);
    }
    next = (prod + count) % AGXW_G15_RING_SLOTS;
    s->devctl_tally += count;

    barrier(b);
    st32(gen_cpu, 0u, s->devctl_tally);
    /* Mirror to SGX+0xd60000 only on StateBlock SoCs while awake (on T6030 RingHeader,
     * sgx+0xd60000 belongs to submit channel 0). */
    if ((s->chip == NULL || s->chip->tx_ring_header == 0u) &&
        (!s->boot_ready || ld8(b->config.regions[AGXW_G17_REGION_HANDOFF].cpu, HANDOFF_SUSPENDED) == 0u))
        hw_w32(b, AGXW_G17_WINDOW_SGX, SGX_HOST_BLOCK, s->devctl_tally);
    st32(st, STATE_WRITE, next);
    barrier(b);
    s->devctl_producer = next;

    int tx = tx_send(b, EP_DOORBELL, AGXW_G15_DEVCTL_DOORBELL,
                     s->boot_ready ? WAIT_TX_RUN_US : WAIT_TX_BOOT_US);
    if (tx != 0)
        return tx;

    if (!wait_retire)
        return 0;

    uint32_t comp_off = (s->chip != NULL && s->chip->tx_ring_header != 0u) ? 8u : STATE_COMPLETION;
    start = ticks(b);
    iters = 0;
    for (;;)
    {
        int pst = pump_mailbox(b, s, !s->boot_ready);
        if (pst != 0)
            return pst;
        int est = drain_event_ring(b, s);
        drain_aux_rings(b, s);
        if (est != 0)
            return est;

        uint32_t rd = ld32(st, STATE_READ);
        uint32_t done = ld32(st, comp_off);
        uint32_t tally = ld32((uint8_t *)s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu, FWDATA_TALLY);
        uint32_t ready = ld32((uint8_t *)s->init[AGXW_G15_ID_CONTROL].buf.cpu, CTRL_READY);
        int tally_ok = (s->chip == NULL || s->chip->is_t6031_legacy != 0u) ? (tally == s->devctl_tally) : 1;
        if (rd == next && done == next && tally_ok && ready == 1u)
            return 0;
        if (agxw_g15_boot_halted(b))
            return AGXW_G17_BOOT_ERR_REPORT;
        if (timed_out(b, start, WAIT_DEVCTL_US, iters++, 2000000u))
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        b->ops.stall_us(b->ops.context, 25u);
    }
}

/* ---- Stop / Fault / Power-Off ------------------------------------------------------ */

static void stop_asc_request(struct agxw_g17_boot *b)
{
    if (b->powered_off || !b->roles[0].cpu_started)
        return;
    uint32_t ctrl = hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL);
    hw_w32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL, ctrl & ~ASC_RUN_BIT);
    b->trace.cpu_stop_requested_mask |= 1u;
}

static int stop_asc_confirm(struct agxw_g17_boot *b)
{
    uint64_t start = ticks(b);
    uint64_t iters = 0;

    stop_asc_request(b);
    for (;;)
    {
        uint32_t ctrl = hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL);
        uint32_t stat = hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_STATUS);
        b->stop_last[0][0] = ctrl;
        b->stop_last[0][1] = stat;
        if ((ctrl & ASC_RUN_BIT) == 0u)
        {
            b->retained_stop = 2u;
            return 0;
        }
        if (timed_out(b, start, WAIT_STOP_US, iters++, 500000u))
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        b->ops.stall_us(b->ops.context, 10u);
    }
}

/* ---- Main Boot Sequence: agxw_g15_boot_run ----------------------------------------- */

int agxw_g15_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                      const struct agxw_g17_boot_config *config)
{
    const struct agxw_g15_chip_spec *chip = NULL;
    const struct g15_iomap_desc *iomaps = NULL;
    size_t iomap_count = 0u;
    struct agxw_g15_boot_state *s = NULL;
    struct agxw_g17_buffer state_buf;
    uint64_t iomap_vas[32];
    int status;

    if (b == NULL || ops == NULL || config == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (b->attempted)
        return AGXW_G17_BOOT_ERR_STATE;

    {
        uint32_t chip_id = config->chip_id;
        if (chip_id == 0u && config->is_g15c == 2u)
            chip_id = 0x6030u;
        chip = agxw_g15_chip_lookup(chip_id);
    }
    if (chip == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    iomaps = g15_chip_iomaps(chip->chip_id, &iomap_count);
    if (iomaps == NULL || iomap_count > 32u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    {
        struct agxw_g17_boot_ops saved_ops = *ops;
        struct agxw_g17_boot_config saved_cfg = *config;
        memset(b, 0, sizeof(*b));
        b->attempted = 1u;
        b->ops = saved_ops;
        b->config = saved_cfg;
    }
    b->roles[0].window = AGXW_G17_WINDOW_GFX;
    b->trace.magic = AGXW_G17_TRACE_MAGIC;
    b->trace.version = AGXW_G17_TRACE_VERSION;
    b->trace.size = (uint32_t)sizeof(b->trace);

    /* 1. Admit config, regions, and counter rate. */
    enter(b, AGXW_G17_STAGE_ADMIT);
    if (b->ops.read32 == NULL || b->ops.write32 == NULL || b->ops.read64 == NULL ||
        b->ops.write64 == NULL || b->ops.sleep_us == NULL || b->ops.stall_us == NULL ||
        b->ops.barrier == NULL || b->ops.tlbi_all == NULL ||
        b->config.graph_ops.allocate == NULL || b->config.graph_ops.sync == NULL ||
        b->config.uat_ops.allocate_page == NULL || b->config.uat_ops.read64 == NULL ||
        b->config.uat_ops.write64 == NULL || b->config.uat_ops.resolve_page == NULL ||
        b->config.lower_root.physical_address == 0u || b->config.lower_root.cpu_cookie == 0u)
        return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, 1u);

    if (b->config.regions[AGXW_G17_REGION_HANDOFF].cpu == NULL ||
        b->config.regions[AGXW_G17_REGION_HANDOFF].size < AGXW_G15C_HANDOFF_MIN ||
        b->config.regions[AGXW_G17_REGION_TTBS].cpu == NULL ||
        b->config.regions[AGXW_G17_REGION_TTBS].size < AGXW_G15C_TTBS_MIN ||
        b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu == NULL ||
        b->config.regions[AGXW_G17_REGION_PAGETABLES].size < AGXW_G15C_PAGETABLES_MIN ||
        b->config.regions[AGXW_G17_REGION_SHARED_L2].cpu == NULL ||
        b->config.regions[AGXW_G17_REGION_SHARED_L2].size < AGXW_G15C_SHARED_L2_MIN ||
        b->config.regions[AGXW_G17_REGION_DATA_GFX].size < chip->min_data_size ||
        b->config.g15c_text.size < chip->min_text_size)
        return fail(b, AGXW_G17_BOOT_ERR_REGION, 2u);

    if ((status = admit_clock(b)) != 0)
        return status;

    /* Allocate single-ASC runtime state via graph_ops (zero WDK dependency). */
    memset(&state_buf, 0, sizeof(state_buf));
    uint32_t state_pages = (uint32_t)((sizeof(*s) + PAGE - 1u) / PAGE);
    if (b->config.graph_ops.allocate(b->config.graph_ops.context, 0x100u, state_pages, &state_buf) != 0 ||
        state_buf.cpu == NULL)
        return fail(b, AGXW_G17_BOOT_ERR_GRAPH, 3u);
    s = (struct agxw_g15_boot_state *)state_buf.cpu;
    memset(s, 0, (size_t)state_pages * (size_t)PAGE);
    s->self_buf = state_buf;
    s->fw_next = HOST_START;
    s->lower_next = LOWER_WORK_START;
    s->chip = chip;
    b->g15 = s;

    /* 2. PMGR Power-On: AFR (if present) then GFX. */
    enter(b, AGXW_G17_STAGE_POWER);
    if (chip->pmgr_afr != 0u)
    {
        if ((status = pmgr_set(b, chip->pmgr_afr, PMGR_PS_ACTIVE,
                               &b->trace.power_before[0], &b->trace.power_after[0])) != 0)
            return fail(b, status, chip->pmgr_afr);
    }
    if ((status = pmgr_set(b, chip->pmgr_gfx, PMGR_PS_ACTIVE,
                           &b->trace.power_before[1], &b->trace.power_after[1])) != 0)
        return fail(b, status, chip->pmgr_gfx);
    if (b->ops.on_power_state != NULL)
        b->ops.on_power_state(b->ops.context, 1u);

    /* 3. Pre-RUN MMIO & Hardware Identity check. */
    enter(b, AGXW_G17_STAGE_IDENTITY);
    hw_w32(b, AGXW_G17_WINDOW_SGX, SGX_START_POKE, SGX_START_POKE_VAL);
    barrier(b);

    uint32_t id_ver = hw_r32(b, AGXW_G17_WINDOW_SGX, SGX_ID_VERSION);
    uint32_t id_cnt = hw_r32(b, AGXW_G17_WINDOW_SGX, SGX_ID_COUNTS_1);
    uint32_t cm0 = hw_r32(b, AGXW_G17_WINDOW_SGX, SGX_CORE_MASK_0);
    uint32_t cm1 = hw_r32(b, AGXW_G17_WINDOW_SGX, SGX_CORE_MASK_1);
    b->trace.id_version = id_ver;
    b->trace.id_counts_1 =
        (chip->is_t6031_legacy != 0u) ? id_cnt : ((id_cnt & ~0xffu) | chip->cores_per_cluster);
    b->trace.core_masks[0] = cm0;
    b->trace.core_masks[1] = cm1;
    b->trace.core_masks[2] = 0u;
    uint32_t core_slots = chip->num_clusters * chip->cores_per_cluster;
    uint64_t mask64 = ((uint64_t)cm1 << 32) | (uint64_t)cm0;
    uint32_t total_cores = 0u;
    for (uint32_t bit = 0; bit < core_slots && bit < 64u; bit++)
        total_cores += (uint32_t)((mask64 >> bit) & 1u);
    b->trace.total_cores = total_cores;

    if (chip->chip_id == 0x6030u)
    {
        uint32_t cpc = id_cnt & 0xffu;
        if (((id_ver >> 24) & 0xffu) != 0x07u || ((id_ver >> 16) & 0xffu) != 0x03u ||
            ((id_cnt >> 16) & 0xfu) != 1u || ((id_cnt >> 8) & 0xffu) != 2u ||
            (cpc != 9u && cpc != 10u) || total_cores == 0u || total_cores > 20u)
            return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, ((uint64_t)id_ver << 32) | id_cnt);
    }
    else if (chip->chip_id == 0x6031u)
    {
        if (id_ver != SGX_EXPECTED_VERSION || id_cnt != SGX_EXPECTED_COUNTS_1 || total_cores == 0u)
            return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, ((uint64_t)id_ver << 32) | id_cnt);
    }
    else if (((id_ver ^ chip->id_ver_val) & chip->id_ver_mask) != 0u ||
             ((id_cnt ^ chip->id_cnt_val) & chip->id_cnt_mask) != 0u ||
             total_cores == 0u ||
             (core_slots < 64u && (mask64 >> core_slots) != 0u))
    {
        return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, ((uint64_t)id_ver << 32) | id_cnt);
    }

    /* Enable GFXCAXI2AF bit 0 (+0x104, +0x108) only on SoCs that require it (T6031, T8132). */
    if (chip->axi2af != 0u)
    {
        hw_w32(b, AGXW_G17_WINDOW_SGX, SGX_AXI2AF_104,
               hw_r32(b, AGXW_G17_WINDOW_SGX, SGX_AXI2AF_104) | 1u);
        hw_w32(b, AGXW_G17_WINDOW_SGX, SGX_AXI2AF_108,
               hw_r32(b, AGXW_G17_WINDOW_SGX, SGX_AXI2AF_108) | 1u);
    }

    /* Cold admission: ASC RUN must be clear. */
    uint32_t asc_ctrl = hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL);
    if ((asc_ctrl & ASC_RUN_BIT) != 0u)
        return fail(b, AGXW_G17_BOOT_ERR_BUSY, asc_ctrl);

    /* 4. UAT Prepare: zero regions, populate SHARED_L2 via kernel_uat_mapper, then zero L1[2]. */
    enter(b, AGXW_G17_STAGE_UAT_PREPARE);
    memset(b->config.regions[AGXW_G17_REGION_HANDOFF].cpu, 0,
           (size_t)b->config.regions[AGXW_G17_REGION_HANDOFF].size);
    clean_poc(b, b->config.regions[AGXW_G17_REGION_HANDOFF].cpu,
              (size_t)b->config.regions[AGXW_G17_REGION_HANDOFF].size);
    memset(b->config.regions[AGXW_G17_REGION_TTBS].cpu, 0,
           (size_t)b->config.regions[AGXW_G17_REGION_TTBS].size);
    clean_poc(b, b->config.regions[AGXW_G17_REGION_TTBS].cpu,
              (size_t)b->config.regions[AGXW_G17_REGION_TTBS].size);
    memset(b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu, 0,
           (size_t)b->config.regions[AGXW_G17_REGION_PAGETABLES].size);
    clean_poc(b, b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu,
              (size_t)b->config.regions[AGXW_G17_REGION_PAGETABLES].size);
    memset(b->config.regions[AGXW_G17_REGION_SHARED_L2].cpu, 0,
           (size_t)b->config.regions[AGXW_G17_REGION_SHARED_L2].size);
    clean_poc(b, b->config.regions[AGXW_G17_REGION_SHARED_L2].cpu,
              (size_t)b->config.regions[AGXW_G17_REGION_SHARED_L2].size);
    memset((void *)(uintptr_t)b->config.lower_root.cpu_cookie, 0, (size_t)PAGE);
    clean_poc(b, (const void *)(uintptr_t)b->config.lower_root.cpu_cookie, (size_t)PAGE);
    barrier(b);

    uint64_t pt_pa = b->config.regions[AGXW_G17_REGION_PAGETABLES].physical;
    uint64_t l2_pa = b->config.regions[AGXW_G17_REGION_SHARED_L2].physical;
    uint64_t lo_pa = b->config.lower_root.physical_address;
    b->trace.lower_root = lo_pa;
    b->trace.upper_root = pt_pa;

    struct agxw_kernel_uat_page upper_root_page = {
        pt_pa,
        (uint64_t)(uintptr_t)b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu,
        pt_pa
    };
    const struct ntasi_agx_uat_params geom42 = {42u, 42u};
    agxw_kernel_uat_init(&b->mapper, &b->config.uat_ops);
    int uat_st = agxw_kernel_uat_configure_geometry(&b->mapper, &b->config.lower_root,
                                                    &upper_root_page, 0u,
                                                    UINT64_MAX - (PAGE - 1u), &geom42);
    if (uat_st != AGXW_KERNEL_UAT_OK)
    {
        b->trace.uat_status = uat_st;
        return fail(b, AGXW_G17_BOOT_ERR_UAT, (uint64_t)(int64_t)uat_st);
    }

    /* Temporarily wire L1[2] -> SHARED_L2 so agxw_kernel_uat_map_pages populates SHARED_L2. */
    st64(b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu, 2u * 8u, (l2_pa & PA_MASK) | 3u);
    barrier(b);

    /* 5. Allocate & map all 31 InitData objects, 12 submit channels, log_buffer, devctl_gen, IO-maps. */
    enter(b, AGXW_G17_STAGE_GRAPH_BUILD);
    for (uint32_t i = 0; i < AGXW_G15_ID_COUNT; i++)
    {
        uint32_t pcls = AGXW_G15_PROT_FW;
        uint64_t lva = 0u;
        uint32_t obj_sz = g15_init_sizes[i];
        if (i == AGXW_G15_ID_GLOBALS)
            obj_sz = chip->globals_size;
        else if (i == AGXW_G15_ID_MAIN)
            obj_sz = chip->main_size +
                     (((b->config.fw_v27_3 != 0u) ||
                       (agxw_g17_fw_text_is_v27_3(b->config.g15c_text.cpu,
                                                  b->config.g15c_text.size) != 0u))
                          ? 4u
                          : 0u);
        else if (i == AGXW_G15_ID_POWER_PERFORMANCE)
            obj_sz = chip->power_perf_size;
        if (i == AGXW_G15_ID_UMA)
        {
            pcls = AGXW_G15_PROT_SHARED;
            lva = LOWER_BOOTSTRAP;
        }
        else if (i == AGXW_G15_ID_PARAMETER)
        {
            pcls = AGXW_G15_PROT_SHARED;
            lva = LOWER_BOOTSTRAP + 0x8000u;
        }
        else if (i == AGXW_G15_ID_RUNTIME || i == AGXW_G15_ID_MAIN ||
                 i == AGXW_G15_ID_ACTIVITY_TILER || i == AGXW_G15_ID_ACTIVITY_FRAGMENT ||
                 i == AGXW_G15_ID_ACTIVITY_COMPUTE)
        {
            pcls = AGXW_G15_PROT_FW_CACHED;
        }
        status = alloc_fw_obj(b, s, i, obj_sz, pcls, lva, &s->init[i]);
        if (status != 0)
            return fail(b, status, i);
    }
    uint32_t ch_ring_sz = chip->tx_ring_header != 0u ? 0x1808u : 0x1800u;
    for (uint32_t i = 0; i < AGXW_G15_SUBMIT_CHANNELS; i++)
    {
        status = alloc_fw_obj(b, s, 0x40u + i * 2u, 0x30u, AGXW_G15_PROT_FW, 0u, &s->ch_state[i]);
        if (status != 0)
            return fail(b, status, 0x40u + i * 2u);
        status = alloc_fw_obj(b, s, 0x41u + i * 2u, ch_ring_sz, AGXW_G15_PROT_FW, 0u, &s->ch_ring[i]);
        if (status != 0)
            return fail(b, status, 0x41u + i * 2u);
    }
    status = alloc_fw_obj(b, s, 0x80u, LOG_BUFFER_SIZE, AGXW_G15_PROT_FW, 0u, &s->log_buffer);
    if (status != 0)
        return fail(b, status, 0x80u);
    status = alloc_fw_obj(b, s, 0x81u, chip->is_t6031_legacy != 0u ? 0x4000u : 0x8000u,
                          AGXW_G15_PROT_FW, 0u, &s->devctl_gen);
    if (status != 0)
        return fail(b, status, 0x81u);

    /* Map all chip IO-map slots into SHARED_L2 (supports N-bank discontiguous MCC slot 3:
     * 2 banks on M3/M4, 8 banks on T6031 M3 Max). */
    enter(b, AGXW_G17_STAGE_GRAPH_BIND);
    for (size_t i = 0; i < iomap_count; i++)
    {
        uint64_t pa_base = iomaps[i].pa & ~(PAGE - 1u);
        uint64_t pa_off = iomaps[i].pa & (PAGE - 1u);
        uint32_t pcls = iomaps[i].mode == 2u ? AGXW_G15_PROT_MMIO_RW : AGXW_G15_PROT_MMIO_RO;
        if (iomaps[i].requested != 0u &&
            iomaps[i].length > iomaps[i].requested &&
            (iomaps[i].length % iomaps[i].requested) == 0u &&
            (iomaps[i].requested & (PAGE - 1u)) == 0u)
        {
            /* Multi-bank loader entry (e.g. slot 3 MCC): adjacent VAs, PA stride +0x2000000. */
            uint32_t nbanks = iomaps[i].length / iomaps[i].requested;
            uint64_t bank_span = (pa_off + iomaps[i].requested + PAGE - 1u) & ~(PAGE - 1u);
            uint32_t bank_pages = (uint32_t)(bank_span / PAGE);
            uint64_t va = agxw_g15_boot_reserve_fw_va(s, bank_span * (uint64_t)nbanks);
            if (va == 0u)
                return fail(b, AGXW_G17_BOOT_ERR_UAT, 0x100u + i);
            for (uint32_t bank = 0u; bank < nbanks; bank++)
            {
                status = agxw_g15_boot_map_fw(b, va + (uint64_t)bank * iomaps[i].requested,
                                              pa_base + (uint64_t)bank * UINT64_C(0x2000000),
                                              bank_pages, pcls);
                if (status != 0)
                    return fail(b, status, 0x200u + i);
            }
            iomap_vas[i] = va + pa_off;
        }
        else
        {
            uint64_t span = (pa_off + iomaps[i].length + PAGE - 1u) & ~(PAGE - 1u);
            uint32_t pages = (uint32_t)(span / PAGE);
            uint64_t va = agxw_g15_boot_reserve_fw_va(s, span);
            if (va == 0u)
                return fail(b, AGXW_G17_BOOT_ERR_UAT, 0x100u + i);
            status = agxw_g15_boot_map_fw(b, va, pa_base, pages, pcls);
            if (status != 0)
                return fail(b, status, 0x200u + i);
            iomap_vas[i] = va + pa_off;
        }
    }

    if ((status = encode_initdata(b, s, iomaps, iomap_count, iomap_vas)) != 0)
        return fail(b, status, 0x300u);

    /* CRITICAL (26B123 cold admission): PAGETABLES MUST be all-zero before ASC RUN!
     * Firmware builds L1[0]/L2[0]/L3 and writes L1[2] = (SHARED_L2_PA & PA_MASK) | 0x403. */
    st64(b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu, 2u * 8u, 0u);
    clean_poc(b, b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu, (size_t)PAGE);
    clean_poc(b, b->config.regions[AGXW_G17_REGION_SHARED_L2].cpu,
              (size_t)b->config.regions[AGXW_G17_REGION_SHARED_L2].size);
    barrier(b);

    /* Publish TTBAT[0] = (lower_root | 1, pagetables | 1) and PPL handoff magic. */
    st64(b->config.regions[AGXW_G17_REGION_TTBS].cpu, 0x00u, (lo_pa & PA_MASK) | TTB_VALID);
    st64(b->config.regions[AGXW_G17_REGION_TTBS].cpu, 0x08u, (pt_pa & PA_MASK) | TTB_VALID);
    clean_poc(b, b->config.regions[AGXW_G17_REGION_TTBS].cpu, 16u);
    st64(b->config.regions[AGXW_G17_REGION_HANDOFF].cpu, HANDOFF_MAGIC_AP, PPL_MAGIC_27_2);
    clean_poc(b, b->config.regions[AGXW_G17_REGION_HANDOFF].cpu, 16u);
    barrier(b);
    hw_tlbi_all(b);

    /* 6. Start ASC CPU & wait for firmware PPL handoff acknowledgement. */
    enter(b, AGXW_G17_STAGE_CPU_START_GFX);
    b->roles[0].cpu_started = 1u;
    b->trace.cpu_started_mask = 1u;
    b->trace.retained = 1u;
    hw_w32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL, asc_ctrl | ASC_RUN_BIT);
    barrier(b);

    {
        uint64_t start = ticks(b);
        uint64_t iters = 0;
        while (ld64(b->config.regions[AGXW_G17_REGION_HANDOFF].cpu, HANDOFF_MAGIC_FW) != PPL_MAGIC_27_2)
        {
            if (timed_out(b, start, WAIT_BOOT_US, iters++, 5000000u))
            {
                stop_asc_request(b);
                return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT,
                            ld64(b->config.regions[AGXW_G17_REGION_HANDOFF].cpu, HANDOFF_MAGIC_FW));
            }
            b->ops.stall_us(b->ops.context, 20u);
        }
    }

    /* Record adopted root[0..2] (firmware has now written L1[2] = SHARED_L2 | 0x403). */
    enter(b, AGXW_G17_STAGE_ADOPT_ROOTS);
    for (uint32_t i = 0; i < 3u; i++)
        b->trace.root_adopted[i] = ld64(b->config.regions[AGXW_G17_REGION_PAGETABLES].cpu, i * 8u);
    if ((b->trace.root_adopted[2] & PA_MASK) != (l2_pa & PA_MASK))
    {
        stop_asc_request(b);
        return fail(b, AGXW_G17_BOOT_ERR_ROOTS, b->trace.root_adopted[2]);
    }

    /* 7. RTKit v12 27.2 Handshake: HELLO -> EPMAP + EP1 echo -> log buffer -> AP_PWR ON. */
    enter(b, AGXW_G17_STAGE_RTKIT_GFX);
    {
        uint64_t start = ticks(b);
        uint64_t iters = 0;
        int ap_pwr_sent = 0;
        for (;;)
        {
            status = pump_mailbox(b, s, 1);
            if (status != 0)
            {
                stop_asc_request(b);
                return fail(b, status, 0x400u);
            }
            /* Once firmware's EP1 crashlog buffer request was echoed, send host 0x8000 log buffer. */
            if (s->crashlog_echoed && !s->log_buffer_sent)
            {
                b->ops.sleep_us(b->ops.context, 1000u);
                uint64_t log_msg = MSG_LOG_BUFFER | ((uint64_t)LOG_BUFFER_PAGES_4K << 44) |
                                   (s->log_buffer.va & UINT64_C(0xfffffffffff));
                status = tx_send(b, EP_CRASHLOG, log_msg, WAIT_TX_BOOT_US);
                if (status != 0)
                {
                    stop_asc_request(b);
                    return fail(b, status, 0x401u);
                }
                s->log_buffer_sent = 1u;
            }
            /* Once EPMAP is done AND host log buffer is sent, request AP power state ON. */
            if (b->roles[0].epmap_done && s->log_buffer_sent && !ap_pwr_sent)
            {
                uint64_t ap_msg = ((uint64_t)MGMT_AP_PWR << 52) | PWR_STATE_ON;
                status = tx_send(b, EP_MGMT, ap_msg, WAIT_TX_BOOT_US);
                if (status != 0)
                {
                    stop_asc_request(b);
                    return fail(b, status, 0x402u);
                }
                ap_pwr_sent = 1;
            }
            if (b->roles[0].ap_ack)
                break;
            if (timed_out(b, start, WAIT_BOOT_US, iters++, 5000000u))
            {
                stop_asc_request(b);
                return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT,
                            ((uint64_t)b->roles[0].hello_done << 0) |
                            ((uint64_t)b->roles[0].epmap_done << 1) |
                            ((uint64_t)s->crashlog_echoed << 2) |
                            ((uint64_t)s->log_buffer_sent << 3) |
                            ((uint64_t)ap_pwr_sent << 4));
            }
            b->ops.sleep_us(b->ops.context, 100u);
        }
    }

    /* Zero host block at SGX+0xd60000 (macOS 27.2 order). */
    if (chip->host_block_ready != 0u)
    {
        static const uint32_t zero_order[13] = {
            0x00u, 0x20u, 0x40u, 0x08u, 0x28u, 0x48u, 0x10u, 0x30u, 0x50u, 0x18u, 0x38u, 0x58u, 0x60u
        };
        for (uint32_t i = 0; i < 13u; i++)
            hw_w32(b, AGXW_G17_WINDOW_SGX, SGX_HOST_BLOCK + zero_order[i], 0u);
        (void)hw_r32(b, AGXW_G17_WINDOW_SGX, SGX_SCRATCH_PROBE);
        (void)hw_r32(b, AGXW_G17_WINDOW_SGX, SGX_HOST_READY);
        hw_w32(b, AGXW_G17_WINDOW_SGX, SGX_HOST_READY, 1u);
        barrier(b);
    }
    else
    {
        static const uint32_t zero_g15s[3] = {0x00u, 0x1808u, 0x3010u};
        for (uint32_t i = 0; i < 3u; i++)
        {
            (void)hw_r32(b, AGXW_G17_WINDOW_SGX, SGX_HOST_BLOCK + zero_g15s[i]);
            hw_w32(b, AGXW_G17_WINDOW_SGX, SGX_HOST_BLOCK + zero_g15s[i], 0u);
        }
        barrier(b);
    }

    /* Start application endpoints 0x20 (FIRMWARE) and 0x21 (DOORBELL). */
    status = tx_send(b, EP_MGMT,
                     ((uint64_t)MGMT_STARTEP << 52) | ((uint64_t)EP_FIRMWARE << 32) |
                         MGMT_STARTEP_FLAG_START,
                     WAIT_TX_BOOT_US);
    if (status == 0)
        status = tx_send(b, EP_MGMT,
                         ((uint64_t)MGMT_STARTEP << 52) | ((uint64_t)EP_DOORBELL << 32) |
                             MGMT_STARTEP_FLAG_START,
                         WAIT_TX_BOOT_US);
    if (status != 0)
    {
        stop_asc_request(b);
        return fail(b, status, 0x410u);
    }

    /* 8. Send InitData root on EP 0x20 & retire boot DevCtl sequence. */
    enter(b, AGXW_G17_STAGE_INITDATA_GFX);
    b->trace.initdata_root[0] = s->init[AGXW_G15_ID_ROOT].va;
    if (chip->is_t6031_legacy != 0u)
    {
        status = tx_send(b, EP_FIRMWARE,
                         EP_INITDATA | (s->init[AGXW_G15_ID_ROOT].va & EP_INITDATA_ADDR_MASK),
                         WAIT_TX_BOOT_US);
        if (status != 0)
        {
            stop_asc_request(b);
            return fail(b, status, 0x500u);
        }
        {
            uint64_t start = ticks(b);
            uint64_t iters = 0;
            uint8_t *ctrl = (uint8_t *)s->init[AGXW_G15_ID_CONTROL].buf.cpu;
            while (ld32(ctrl, CTRL_READY) != 1u)
            {
                status = pump_mailbox(b, s, 1);
                if (status != 0)
                {
                    stop_asc_request(b);
                    return fail(b, status, 0x501u);
                }
                (void)drain_event_ring(b, s);
                drain_aux_rings(b, s);
                if (timed_out(b, start, WAIT_BOOT_US, iters++, 2000000u))
                {
                    stop_asc_request(b);
                    return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT, 0x502u);
                }
                b->ops.sleep_us(b->ops.context, 200u);
            }
            b->ops.sleep_us(b->ops.context, 5000u);
        }
        status = tx_send(b, EP_DOORBELL, AGXW_G15_DEVCTL_INIT_DOORBELL, WAIT_TX_BOOT_US);
        if (status != 0)
        {
            stop_asc_request(b);
            return fail(b, status, 0x503u);
        }

        enter(b, AGXW_G17_STAGE_OPENINGS);
        {
            uint8_t *fw = (uint8_t *)s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu;
            uint32_t sched = ld32(fw, FWDATA_SCHEDULER);
            if (sched > 1u)
            {
                stop_asc_request(b);
                return fail(b, AGXW_G17_BOOT_ERR_BUSY, sched);
            }
            if (sched == 0u)
            {
                st32(fw, FWDATA_SCHEDULER, 1u);
                barrier(b);
            }
            const uint32_t boot_ops[2] = {DEVCTL_OP_IMPORT_GLOBALS, DEVCTL_OP_START};
            status = devctl_submit_batch(b, s, boot_ops, 2u, 1);
            if (status != 0)
            {
                stop_asc_request(b);
                return fail(b, status, 0x600u);
            }
        }

        enter(b, AGXW_G17_STAGE_IDLE_POLICY);
        status = tx_send(b, EP_DOORBELL, AGXW_G15_RECEIVE_DOORBELL, WAIT_TX_BOOT_US);
        if (status != 0)
        {
            stop_asc_request(b);
            return fail(b, status, 0x700u);
        }
    }
    else
    {
        /* Linux g16/boot.rs 26B123 start (T8122 / T6030 / T8132): stage boot NOP (0x19),
         * send EP_INITDATA + init_kick, wait READY + DevCtl 1, then IMPORT_GLOBALS (0x35)
         * and START/IDLE_POWER_OFF (0x0a), then receive_kick. */
        uint8_t *st_cpu = (uint8_t *)s->init[AGXW_G15_ID_DEVCTRL_STATE].buf.cpu;
        uint8_t *rg_cpu = (uint8_t *)s->init[AGXW_G15_ID_DEVCTRL_RING].buf.cpu;
        uint8_t *gen_cpu = (uint8_t *)s->devctl_gen.buf.cpu;
        uint32_t comp_off = chip->tx_ring_header != 0u ? 8u : STATE_COMPLETION;

        memset(rg_cpu, 0, DEVCTL_RECORD_SIZE);
        st32(rg_cpu, 0u, chip->devctl_op_nop);
        barrier(b);
        st32(gen_cpu, 0u, 1u);
        if (chip->tx_ring_header == 0u)
            hw_w32(b, AGXW_G17_WINDOW_SGX, SGX_HOST_BLOCK, 1u);
        st32(st_cpu, STATE_WRITE, 1u);
        barrier(b);
        s->devctl_producer = 1u;
        s->devctl_tally = 1u;

        status = tx_send(b, EP_FIRMWARE,
                         EP_INITDATA | (s->init[AGXW_G15_ID_ROOT].va & EP_INITDATA_ADDR_MASK),
                         WAIT_TX_BOOT_US);
        if (status == 0)
            status = tx_send(b, EP_DOORBELL,
                             chip->tx_ring_header != 0u ? AGXW_G15_DEVCTL_DOORBELL
                                                        : AGXW_G15_DEVCTL_INIT_DOORBELL,
                             WAIT_TX_BOOT_US);
        if (status != 0)
        {
            stop_asc_request(b);
            return fail(b, status, 0x500u);
        }
        {
            uint64_t start = ticks(b);
            uint64_t iters = 0;
            uint8_t *ctrl = (uint8_t *)s->init[AGXW_G15_ID_CONTROL].buf.cpu;
            for (;;)
            {
                status = pump_mailbox(b, s, 1);
                if (status != 0)
                {
                    stop_asc_request(b);
                    return fail(b, status, 0x501u);
                }
                (void)drain_event_ring(b, s);
                drain_aux_rings(b, s);
                if (ld32(ctrl, CTRL_READY) == 1u &&
                    ld32(st_cpu, STATE_READ) == 1u &&
                    ld32(st_cpu, comp_off) == 1u)
                    break;
                if (timed_out(b, start, WAIT_BOOT_US, iters++, 2000000u))
                {
                    stop_asc_request(b);
                    return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT, 0x502u);
                }
                b->ops.sleep_us(b->ops.context, 200u);
            }
        }

        enter(b, AGXW_G17_STAGE_OPENINGS);
        {
            const uint32_t op_import = chip->devctl_op_import_globals;
            status = devctl_submit_batch(b, s, &op_import, 1u, 1);
            if (status != 0)
            {
                stop_asc_request(b);
                return fail(b, status, 0x600u);
            }
            uint8_t *fw = (uint8_t *)s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu;
            uint32_t sched = ld32(fw, FWDATA_SCHEDULER);
            if (sched > 1u)
            {
                stop_asc_request(b);
                return fail(b, AGXW_G17_BOOT_ERR_BUSY, sched);
            }
            if (sched == 0u)
            {
                st32(fw, FWDATA_SCHEDULER, 1u);
                barrier(b);
            }
            const uint32_t op_start = DEVCTL_OP_START;
            status = devctl_submit_batch(b, s, &op_start, 1u, 1);
            if (status != 0)
            {
                stop_asc_request(b);
                return fail(b, status, 0x601u);
            }
        }

        enter(b, AGXW_G17_STAGE_IDLE_POLICY);
        status = tx_send(b, EP_DOORBELL,
                         chip->tx_ring_header != 0u ? AGXW_G15S_RECEIVE_DOORBELL
                                                    : AGXW_G15_RECEIVE_DOORBELL,
                         WAIT_TX_BOOT_US);
        if (status != 0)
        {
            stop_asc_request(b);
            return fail(b, status, 0x700u);
        }
    }
    for (uint32_t i = 0; i < 10u; i++)
    {
        b->ops.sleep_us(b->ops.context, 2000u);
        status = pump_mailbox(b, s, 1);
        if (status != 0)
        {
            stop_asc_request(b);
            return fail(b, status, 0x701u);
        }
        int est = drain_event_ring(b, s);
        drain_aux_rings(b, s);
        if (est != 0 || ld32((uint8_t *)s->init[AGXW_G15_ID_CONTROL].buf.cpu, CTRL_READY) != 1u)
        {
            stop_asc_request(b);
            return fail(b, est != 0 ? est : AGXW_G17_BOOT_ERR_PROTOCOL, 0x702u);
        }
    }

    b->roles[0].acked = 1u;
    b->trace.role[0].initdata_acked = 1u;
    b->perf_policy_applied =
        (b->config.perf_policy != 0u) ? b->config.perf_policy : AGXW_G17_PERF_NATIVE;
    b->current_effort = AGXW_G17_EFFORT_MAX;
    s->boot_ready = 1u;
    b->running = 1u;
    enter(b, AGXW_G17_STAGE_RUNNING);
    return AGXW_G17_BOOT_OK;
}

/*
 * Detect cold power loss (S4 hibernate / full GPU power gate) on single-ASC
 * G15C/G15S/G15G/G16G SoCs (T6031, T6030, T8122, T8132).
 *
 * CRITICAL: Must NOT dereference b->g15 because AgxwG17SessionColdRestartLocked
 * releases held allocations (including b->g15) before agxw_g17_boot_run_cold()
 * calls agxw_g17_boot_power_lost() a second time. Derive chip PMGR offsets
 * directly from b->config.chip_id.
 */
uint32_t agxw_g15_boot_power_lost(struct agxw_g17_boot *b)
{
    const struct agxw_g17_memory_region *g;
    const struct agxw_g15_chip_spec *chip;
    uint32_t chip_id;
    uint32_t ps;
    uint32_t asc_ctrl;

    if (b == NULL || b->config.is_g15c == 0u)
        return AGXW_G17_POWER_KEPT;
    if (b->suspended_off && !b->faulted)
        return AGXW_G17_POWER_LOST_DOMAIN;
    if (!b->attempted || !b->running || b->faulted || b->powered_off)
        return AGXW_G17_POWER_KEPT;
    g = b->config.regions;
    if (g[AGXW_G17_REGION_HANDOFF].cpu == NULL || g[AGXW_G17_REGION_TTBS].cpu == NULL)
        return AGXW_G17_POWER_KEPT;

    /* Memory checks first (zero MMIO reads on cold S4 image restore). */
    if (ld64(g[AGXW_G17_REGION_HANDOFF].cpu, HANDOFF_MAGIC_AP) != PPL_MAGIC_27_2 ||
        ld64(g[AGXW_G17_REGION_HANDOFF].cpu, HANDOFF_MAGIC_FW) != PPL_MAGIC_27_2)
        return AGXW_G17_POWER_LOST_HANDOFF;
    if (ld64(g[AGXW_G17_REGION_TTBS].cpu, 0x00u) != ((b->trace.lower_root & PA_MASK) | TTB_VALID) ||
        ld64(g[AGXW_G17_REGION_TTBS].cpu, 0x08u) != ((b->trace.upper_root & PA_MASK) | TTB_VALID))
        return AGXW_G17_POWER_LOST_ROOT;

    chip_id = b->config.chip_id;
    if (chip_id == 0u && b->config.is_g15c == 2u)
        chip_id = 0x6030u;
    chip = agxw_g15_chip_lookup(chip_id);
    if (chip == NULL || b->ops.read32 == NULL)
        return AGXW_G17_POWER_KEPT;

    /* Check PMGR GFX power state before touching ASC registers. */
    ps = hw_r32(b, AGXW_G17_WINDOW_SGX, chip->pmgr_gfx);
    if (((ps >> PMGR_ACTUAL_SHIFT) & PMGR_TARGET_MASK) != PMGR_PS_ACTIVE)
        return AGXW_G17_POWER_LOST_DOMAIN;

    asc_ctrl = hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL);
    if ((asc_ctrl & ASC_RUN_BIT) == 0u)
        return AGXW_G17_POWER_LOST_CPU;

    return AGXW_G17_POWER_KEPT;
}

/* ---- Runtime Polling, Submit Channels, Contexts, Effort, Telemetry ----------------- */

int agxw_g15_boot_halted(struct agxw_g17_boot *b)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (s == NULL || s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu == NULL)
        return 0;
    uint32_t phase = ld32((uint8_t *)s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu, FWDATA_PHASE);
    if (phase == 1u || phase == 3u)
    {
        s->halted = 1u;
        return 1;
    }
    return 0;
}

uint32_t agxw_g15_boot_phase(const struct agxw_g17_boot *b)
{
    const struct agxw_g15_boot_state *s =
        (b != NULL) ? (const struct agxw_g15_boot_state *)b->g15 : NULL;
    if (s == NULL || s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu == NULL)
        return 0u;
    return ld32((const uint8_t *)s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu, FWDATA_PHASE);
}

struct agxw_g15_recover_diag *agxw_g15_boot_recover_diag(struct agxw_g17_boot *b)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || s == NULL || !b->config.is_g15c)
        return NULL;
    if (s->recover_diag.magic != AGXW_G15_RECOVER_DIAG_MAGIC)
    {
        memset(&s->recover_diag, 0, sizeof(s->recover_diag));
        s->recover_diag.magic = AGXW_G15_RECOVER_DIAG_MAGIC;
        s->recover_diag.version = AGXW_G15_RECOVER_DIAG_VERSION;
        s->recover_diag.size = (uint32_t)sizeof(s->recover_diag);
    }
    s->recover_diag.boot_recoveries_ok = s->recoveries_succeeded;
    s->recover_diag.boot_recoveries_failed = s->recoveries_failed;
    s->recover_diag.error_events = s->error_events;
    s->recover_diag.last_error_word0 = s->last_error_words[0];
    return &s->recover_diag;
}

struct agxw_g15_fault_log *agxw_g15_boot_fault_log(struct agxw_g17_boot *b)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || s == NULL || !b->config.is_g15c)
        return NULL;
    s->fault_log.magic = AGXW_G15_FAULT_LOG_MAGIC;
    s->fault_log.version = AGXW_G15_FAULT_LOG_VERSION;
    s->fault_log.size = (uint32_t)sizeof(s->fault_log);
    return &s->fault_log;
}

int agxw_g15_boot_has_fault_snapshot(const struct agxw_g17_boot *b)
{
    const struct agxw_g15_boot_state *s =
        (b != NULL) ? (const struct agxw_g15_boot_state *)b->g15 : NULL;
    return (s != NULL && s->has_fault_snapshot != 0u) ? 1 : 0;
}

void agxw_g15_boot_clear_fault_capture(struct agxw_g17_boot *b)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (s == NULL)
        return;
    memset(s->diag_words, 0, sizeof(s->diag_words));
    memset(s->scs_regs, 0, sizeof(s->scs_regs));
}

void agxw_g15_boot_capture_fault_snapshot(struct agxw_g17_boot *b)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || s == NULL || b->powered_off)
        return;
    capture_gmmu_fault_banks(b, s);
}

int agxw_g15_boot_drain_recovery_rings(struct agxw_g17_boot *b)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    int st;
    if (b == NULL || s == NULL || !b->running || b->faulted || b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;
    st = pump_mailbox(b, s, 0);
    if (st != 0)
        return st;
    (void)drain_event_ring(b, s);
    drain_aux_rings(b, s);
    return 0;
}

/*
 * 26B123 G15C same-boot firmware recovery handshake (matching Linux g16/recovery.rs):
 *   FirmwareData + 0x5190 (FWDATA_PHASE): 1 (FW halted) -> 2 (host ack) -> 3 (FW aborted) -> 0 (host resume).
 *   FirmwareData + 0x5180 (FWDATA_GENERATION): u64 must remain unchanged from phase 1 through phase 3.
 * Returns 0 on clean same-boot recovery (GPU remains live at running=1, faulted=0);
 * returns negative AGXW_G17_BOOT_ERR_* if firmware crashed, timed out, or violated protocol.
 */
int agxw_g15_boot_recover(struct agxw_g17_boot *b, int has_inflight,
                          void (*on_phase1)(void *ctx), void *ctx)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || s == NULL || !b->running || b->faulted || b->powered_off ||
        s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu == NULL)
        return AGXW_G17_BOOT_ERR_STATE;

    uint8_t *fw = (uint8_t *)s->init[AGXW_G15_ID_FIRMWARE_DATA].buf.cpu;
    uint64_t start = (b->ops.counter != NULL) ? b->ops.counter(b->ops.context) : 0u;
    uint32_t polls = 0u;
    int answered = 0;
    uint64_t gen = 0u;

    for (;;)
    {
        int mst = pump_mailbox(b, s, 0);
        if (mst != 0)
        {
            s->recoveries_failed++;
            return mst;
        }
        (void)drain_event_ring(b, s);
        drain_aux_rings(b, s);

        barrier(b);
        uint32_t phase = ld32(fw, FWDATA_PHASE);

        if (phase == 1u && !answered)
        {
            gen = ld64(fw, FWDATA_GENERATION);
            /* Capture live GMMU fault banks + XRAY while firmware is halted in phase 1
             * (before acknowledging 2; firmware may mutate/clear state on resume). */
            capture_gmmu_fault_banks(b, s);
            if (on_phase1 != NULL)
                on_phase1(ctx);
            barrier(b);
            st32(fw, FWDATA_PHASE, 2u);
            barrier(b);
            answered = 1;
            continue;
        }
        if (phase == 3u && answered)
        {
            uint64_t cur_gen = ld64(fw, FWDATA_GENERATION);
            if (cur_gen != gen)
            {
                s->recoveries_failed++;
                return AGXW_G17_BOOT_ERR_PROTOCOL;
            }
            (void)drain_event_ring(b, s);
            drain_aux_rings(b, s);
            barrier(b);
            st32(fw, FWDATA_PHASE, 0u);
            barrier(b);
            s->halted = 0u;
            s->last_recovery_gen = gen;
            s->recoveries_succeeded++;
            return AGXW_G17_BOOT_OK;
        }
        if ((phase != 0u && !answered) || (phase != 2u && answered))
        {
            s->recoveries_failed++;
            return AGXW_G17_BOOT_ERR_PROTOCOL;
        }

        /* Phantom trailing phase-0 error notification on an idle GPU (g16/recovery/logic.rs). */
        if (phase == 0u && !answered && !has_inflight)
        {
            int elapsed_50ms = 0;
            if (b->ops.counter != NULL && b->ticks_per_us != 0u)
            {
                uint64_t now = b->ops.counter(b->ops.context);
                if (now > start && now - start >= UINT64_C(50000) * (uint64_t)b->ticks_per_us)
                    elapsed_50ms = 1;
            }
            else if (polls >= 500u)
            {
                elapsed_50ms = 1;
            }
            if (elapsed_50ms)
            {
                s->halted = 0u;
                s->recoveries_succeeded++;
                return AGXW_G17_BOOT_OK;
            }
        }

        polls++;
        int expired = 0;
        if (b->ops.counter != NULL && b->ticks_per_us != 0u)
        {
            uint64_t now = b->ops.counter(b->ops.context);
            if (now > start && now - start >= UINT64_C(1000000) * (uint64_t)b->ticks_per_us)
                expired = 1;
        }
        else if (polls >= 10000u)
        {
            expired = 1;
        }
        if (expired)
        {
            s->recoveries_failed++;
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        }
        if (b->ops.sleep_us != NULL)
            b->ops.sleep_us(b->ops.context, 100u);
    }
}

int agxw_g15_boot_poll_events(struct agxw_g17_boot *b)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    int st;
    if (b == NULL || s == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    st = pump_mailbox(b, s, 0);
    if (st != 0)
        return st;
    st = drain_event_ring(b, s);
    if (st != 0)
        return st;
    if (agxw_g15_boot_halted(b))
        return AGXW_G17_BOOT_ERR_REPORT;
    return 0;
}

int agxw_g15_boot_poll(struct agxw_g17_boot *b)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    int st;
    if (b == NULL || s == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    st = pump_mailbox(b, s, 0);
    if (st != 0)
        return st;
    st = drain_event_ring(b, s);
    drain_aux_rings(b, s);
    if (st != 0)
        return st;
    if (agxw_g15_boot_halted(b))
        return AGXW_G17_BOOT_ERR_REPORT;
    return 0;
}

int agxw_g15_boot_reports_pending(struct agxw_g17_boot *b)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || s == NULL || !b->running || b->faulted)
        return 0;
    uint8_t *ev = (uint8_t *)s->init[AGXW_G15_ID_EVENT_STATE].buf.cpu;
    if (ld32(ev, STATE_READ) != ld32(ev, STATE_WRITE))
        return 1;
    uint8_t *st = (uint8_t *)s->init[AGXW_G15_ID_STATISTICS_STATE].buf.cpu;
    if (ld32(st, STATE_READ) != ld32(st, STATE_WRITE))
        return 1;
    uint8_t *lg = (uint8_t *)s->init[AGXW_G15_ID_LOG_STATE].buf.cpu;
    for (uint32_t i = 0; i < LOG_SUBRINGS; i++)
    {
        size_t off = (size_t)i * LOG_STATE_STRIDE;
        if (ld32(lg, off + STATE_READ) != ld32(lg, off + STATE_WRITE))
            return 1;
    }
    return 0;
}

int agxw_g15_boot_reports_need_wake(struct agxw_g17_boot *b)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || s == NULL || !b->running || b->faulted)
        return 0;
    uint8_t *ev = (uint8_t *)s->init[AGXW_G15_ID_EVENT_STATE].buf.cpu;
    if (ld32(ev, STATE_READ) != ld32(ev, STATE_WRITE))
        return 1;
    uint8_t *st = (uint8_t *)s->init[AGXW_G15_ID_STATISTICS_STATE].buf.cpu;
    if (ld32(st, STATE_READ) != ld32(st, STATE_WRITE))
        return 1;
    return 0;
}

int agxw_g15_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload)
{
    if (b == NULL || role != 0u || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    return tx_send(b, EP_DOORBELL, payload, WAIT_TX_RUN_US);
}

int agxw_g15_boot_channel_idle(struct agxw_g17_boot *b, uint32_t channel)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || s == NULL || channel >= 3u)
        return 0;
    uint8_t *st = (uint8_t *)s->ch_state[channel].buf.cpu;
    uint8_t *rg = (uint8_t *)s->ch_ring[channel].buf.cpu;
    uint32_t prod = s->ch_producer[channel];
    if (s->chip != NULL && s->chip->tx_ring_header != 0u)
        return ld32(st, STATE_READ) == prod && ld32(rg, 0u) == prod;
    /* StateBlock submit channels (0..11) advance STATE_READ (+0x00) only;
     * STATE_COMPLETION (+0x10) is used by DevCtl, never by submit channels. */
    return ld32(st, STATE_READ) == prod && ld32(st, STATE_WRITE) == prod;
}

uint32_t agxw_g15_boot_channel_producer(const struct agxw_g17_boot *b, uint32_t channel)
{
    const struct agxw_g15_boot_state *s =
        (b != NULL) ? (const struct agxw_g15_boot_state *)b->g15 : NULL;
    if (s == NULL || channel >= 3u)
        return 0u;
    return s->ch_producer[channel];
}

int agxw_g15_boot_channel_passed(const struct agxw_g17_boot *b, uint32_t channel, uint32_t start,
                                 uint32_t record)
{
    const struct agxw_g15_boot_state *s =
        (b != NULL) ? (const struct agxw_g15_boot_state *)b->g15 : NULL;
    if (s == NULL || channel >= 3u)
        return 0;
    const uint8_t *st = (const uint8_t *)s->ch_state[channel].buf.cpu;
    uint32_t rd = ld32(st, STATE_READ);
    uint32_t tail = s->ch_producer[channel];
    uint32_t dc = (rd + AGXW_G15_RING_SLOTS - start) % AGXW_G15_RING_SLOTS;
    uint32_t dh = (record + AGXW_G15_RING_SLOTS - start) % AGXW_G15_RING_SLOTS;
    uint32_t dt = (tail + AGXW_G15_RING_SLOTS - start) % AGXW_G15_RING_SLOTS;
    return dh <= dc && dc <= dt;
}

int agxw_g15_boot_enqueue_channel(struct agxw_g17_boot *b, uint32_t channel, uint64_t qinfo_va,
                                  uint32_t kind, uint16_t head, uint8_t event)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || s == NULL || !b->running || b->faulted || channel >= 3u)
        return AGXW_G17_BOOT_ERR_STATE;

    uint8_t *st = (uint8_t *)s->ch_state[channel].buf.cpu;
    uint8_t *rg = (uint8_t *)s->ch_ring[channel].buf.cpu;
    uint32_t prod = s->ch_producer[channel];
    uint32_t next = (prod + 1u) % AGXW_G15_RING_SLOTS;
    int is_hdr = (s->chip != NULL && s->chip->tx_ring_header != 0u);

    uint8_t *rec = rg + (is_hdr ? 8u : 0u) + (size_t)prod * SUBMIT_RECORD_SIZE;
    memset(rec, 0, SUBMIT_RECORD_SIZE);
    {
        /* Firmware (0x399c8) expects 24 MHz AIC ticks; convert from host counter rate. */
        uint64_t ts = 0u;
        if (b->ops.counter != NULL)
        {
            uint64_t raw = b->ops.counter(b->ops.context);
            if (b->ticks_per_us > 24u)
                ts = (raw / (uint64_t)b->ticks_per_us) * 24u +
                     ((raw % (uint64_t)b->ticks_per_us) * 24u) / (uint64_t)b->ticks_per_us;
            else
                ts = raw;
        }
        put64u(rec, 0x00u, ts);
    }
    put64u(rec, 0x08u, qinfo_va);
    put32u(rec, 0x10u, kind);
    rec[0x14u] = (uint8_t)(head & 0xffu);
    rec[0x15u] = (uint8_t)(head >> 8);
    rec[0x16u] = event;
    rec[0x17u] = s->ch_queue_seen[channel] == 0u ? 1u : 0u;
    s->ch_queue_seen[channel] = 1u;

    barrier(b);
    if (is_hdr)
        st32(rg, 0u, next);
    else
        st32(st, STATE_WRITE, next);
    barrier(b);
    s->ch_producer[channel] = next;
    return 0;
}

int agxw_g15_boot_ring_doorbell(struct agxw_g17_boot *b, uint32_t channel)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || s == NULL || !b->running || b->faulted || channel >= 3u)
        return AGXW_G17_BOOT_ERR_STATE;
    return tx_send(b, EP_DOORBELL, AGXW_G15_DOORBELL_BASE | (uint64_t)channel, WAIT_TX_RUN_US);
}

int agxw_g15_boot_submit_channel(struct agxw_g17_boot *b, uint32_t channel, uint64_t qinfo_va,
                                 uint32_t kind, uint16_t head, uint8_t event)
{
    int st = agxw_g15_boot_enqueue_channel(b, channel, qinfo_va, kind, head, event);
    if (st != 0)
        return st;
    return agxw_g15_boot_ring_doorbell(b, channel);
}

static int valid_context_ttbs(uint32_t ctx, uint64_t ttb0, uint64_t ttb1, int allow_zero)
{
    if (ctx < CONTEXT_MIN || ctx > CONTEXT_MAX)
        return 0;
    if (allow_zero && ttb0 == 0u && ttb1 == 0u)
        return 1;
    if ((ttb0 & TTB_VALID) == 0u || (ttb1 & TTB_VALID) == 0u)
        return 0;
    if ((ttb0 >> 48) != ctx || (ttb1 >> 48) != ctx)
        return 0;
    return 1;
}

static int write_context_locked(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                uint64_t ttb1, int require_empty, int use_lock)
{
    uint8_t *ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    size_t off = (size_t)ctx * 16u;
    int st;

    if (ttbs == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    if (ttb0 == 0u && ttb1 == 0u && (b->job_contexts & (UINT64_C(1) << ctx)) != 0u)
        return AGXW_G17_BOOT_ERR_BUSY;

    if (use_lock)
    {
        st = handoff_lock(b);
        if (st != 0)
            return st;
    }
    if (require_empty && (ld64(ttbs, off) != 0u || ld64(ttbs, off + 8u) != 0u))
    {
        if (use_lock)
            handoff_unlock(b);
        return AGXW_G17_BOOT_ERR_BUSY;
    }
    st64(ttbs, off, ttb0);
    st64(ttbs, off + 8u, ttb1);
    clean_poc(b, ttbs + off, 16u);
    barrier(b);
    if (use_lock)
        handoff_unlock(b);
    hw_tlbi_asid(b, ctx);
    return 0;
}

int agxw_g15_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1)
{
    if (b == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    if (!valid_context_ttbs(ctx, ttb0, ttb1, 0))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    return write_context_locked(b, ctx, ttb0, ttb1, 1, 1);
}

int agxw_g15_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1)
{
    if (b == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    if (!valid_context_ttbs(ctx, ttb0, ttb1, 1))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    return write_context_locked(b, ctx, ttb0, ttb1, 0, 1);
}

int agxw_g15_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1)
{
    if (b == NULL || b->config.regions[AGXW_G17_REGION_TTBS].cpu == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    if (!valid_context_ttbs(ctx, ttb0, ttb1, 1))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    int live = (b->running && !b->faulted && !b->powered_off);
    return write_context_locked(b, ctx, ttb0, ttb1, 0, live);
}

void agxw_g15_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    struct agxw_g15_boot_state *s;
    if (b == NULL)
        return;
    s = (struct agxw_g15_boot_state *)b->g15;
    if (s != NULL && (s->first_fault_status & 1u) == 0u && s->fault_status[0] == 0u &&
        s->fault_status[1] == 0u && s->fault_status[2] == 0u && s->fault_status[3] == 0u)
        capture_gmmu_fault_banks(b, s);
    if (s != NULL)
    {
        if ((s->first_fault_status & 1u) != 0u && s->first_fault_addr != 0u)
        {
            detail = s->first_fault_addr;
        }
        else
        {
            for (uint32_t bank = 0u; bank < 4u; bank++)
            {
                if (s->fault_status[bank] != 0u && s->fault_addr[bank] != 0u)
                {
                    detail = s->fault_addr[bank];
                    break;
                }
            }
        }
    }
    b->faulted = 1u;
    b->running = 0u;
    (void)fail(b, status, detail);
    stop_asc_request(b);
}

int agxw_g15_boot_stop_retained(struct agxw_g17_boot *b)
{
    if (b == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    b->running = 0u;
    b->retained_stop = 1u;
    int st = stop_asc_confirm(b);
    if (b->ops.on_power_state != NULL)
        b->ops.on_power_state(b->ops.context, 0u);
    return st;
}

int agxw_g15_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out)
{
    if (b == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (b->powered_off)
        return 0;

    b->running = 0u;
    int st = stop_asc_confirm(b);
    if (out != NULL)
    {
        out->control[0] = b->stop_last[0][0];
        out->status[0] = b->stop_last[0][1];
    }
    if (st != 0)
    {
        if (out != NULL)
            out->step = AGXW_G17_GPU_OFF_STEP_FW_STOP;
        return st;
    }
    if (b->ops.on_power_state != NULL)
        b->ops.on_power_state(b->ops.context, 0u);

    const struct agxw_g15_boot_state *s = (const struct agxw_g15_boot_state *)b->g15;
    uint32_t reg_gfx = (s != NULL && s->chip != NULL) ? s->chip->pmgr_gfx : PMGR_GFX;
    uint32_t reg_afr = (s != NULL && s->chip != NULL) ? s->chip->pmgr_afr : PMGR_AFR;
    uint32_t gfx_after = 0, afr_after = 0;
    st = pmgr_set(b, reg_gfx, PMGR_PS_OFF, NULL, &gfx_after);
    if (out != NULL)
        out->power_gfx = gfx_after;
    if (st != 0)
    {
        if (out != NULL)
        {
            out->step = AGXW_G17_GPU_OFF_STEP_POWER;
            out->domain = reg_gfx;
        }
        return st;
    }
    if (reg_afr != 0u)
    {
        st = pmgr_set(b, reg_afr, PMGR_PS_OFF, NULL, &afr_after);
        if (out != NULL)
            out->power_gpx = afr_after;
        if (st != 0)
        {
            if (((b->trace.power_before[0] >> PMGR_ACTUAL_SHIFT) & PMGR_TARGET_MASK) != PMGR_PS_ACTIVE)
            {
                if (out != NULL)
                {
                    out->step = AGXW_G17_GPU_OFF_STEP_POWER;
                    out->domain = reg_afr;
                }
                return st;
            }
        }
    }
    b->powered_off = 1u;
    return 0;
}

int agxw_g15_boot_set_effort(struct agxw_g17_boot *b, uint32_t effort)
{
    struct agxw_g15_boot_state *s = (b != NULL) ? (struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || s == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    if (effort > AGXW_G17_EFFORT_MAX)
        effort = AGXW_G17_EFFORT_MAX;
    uint32_t top_st = (s->chip != NULL) ? s->chip->top_state : G15C_TOP_STATE;
    uint32_t max_cap = top_st * 100u;
    uint32_t span = (max_cap > 100u) ? (max_cap - 100u) : 0u;
    uint32_t cap = 100u + (uint32_t)(((uint64_t)effort * (uint64_t)span) / AGXW_G17_EFFORT_MAX);
    cap = ((cap + 50u) / 100u) * 100u;
    if (cap < 100u)
        cap = 100u;
    if (cap > max_cap)
        cap = max_cap;
    if (cap == s->pstate_cap)
    {
        b->current_effort = effort;
        return 0;
    }
    uint8_t *g = (uint8_t *)s->init[AGXW_G15_ID_GLOBALS].buf.cpu;
    uint8_t *pp = (uint8_t *)s->init[AGXW_G15_ID_POWER_PERFORMANCE].buf.cpu;
    st32(g, 0x08cu, cap);
    st32(g, 0x090u, cap);
    st32(g, 0x09cu, cap);
    if (pp != NULL)
        st32(pp, 0x2220u, cap);
    barrier(b);
    s->pstate_cap = cap;
    b->current_effort = effort;
    b->perf.updates++;
    b->perf.last_state = cap / 100u;
    return 0;
}

int agxw_g15_boot_read_perf(const struct agxw_g17_boot *b, struct agxw_g17_perf_snapshot *out)
{
    const struct agxw_g15_boot_state *s =
        (b != NULL) ? (const struct agxw_g15_boot_state *)b->g15 : NULL;
    const struct agxw_g15_chip_spec *chip = (s != NULL) ? s->chip : NULL;
    const uint8_t *pp;
    uint32_t hw_act = 0u, hw_tgt = 0u, hw_cur = 0u, freq_f32 = 0u;
    uint32_t ps = 0u, tgt_ps = 0u;
    uint32_t top_st = (chip != NULL) ? chip->top_state : G15C_TOP_STATE;

    if (b == NULL || s == NULL || out == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    memset(out, 0, sizeof(*out));

    pp = (const uint8_t *)s->init[AGXW_G15_ID_POWER_PERFORMANCE].buf.cpu;
    if (pp != NULL)
    {
        if (b->ops.barrier)
            b->ops.barrier(b->ops.context);
        hw_act = ld32(pp, 0x2cu);
        hw_tgt = ld32(pp, 0x30u);
        hw_cur = ld32(pp, 0x38u);
        freq_f32 = ld32(pp, 0x58u);
    }

    if (hw_cur > 0u && hw_cur <= top_st)
        ps = hw_cur;
    else if (hw_act > 0u && hw_act <= top_st)
        ps = hw_act;
    else if (s->has_stats_pstate != 0u && s->last_stats_pstate <= top_st)
        ps = s->last_stats_pstate;

    if (ps > top_st)
        ps = top_st;

    if (hw_tgt > 0u && hw_tgt <= top_st)
        tgt_ps = hw_tgt;
    else
        tgt_ps = s->pstate_cap / 100u;
    if (tgt_ps > top_st)
        tgt_ps = top_st;

    out->actual_pstate = ps;
    out->tgt_pstate = tgt_ps;
    out->max_pstate = top_st;
    if (chip != NULL)
    {
        out->freq_mhz = chip->freq_a[ps];
        out->max_freq_mhz = chip->freq_a[top_st];
        out->voltage_mv = chip->core_mv[ps];
        out->max_voltage_mv = chip->core_mv[top_st];
    }
    else
    {
        out->freq_mhz = g15c_freq_a[ps];
        out->max_freq_mhz = g15c_freq_a[G15C_TOP_STATE];
        out->voltage_mv = (b->config.is_g15c == 2u) ? g15s_core_mv[ps] : g15c_core_mv[ps][0];
        out->max_voltage_mv = (b->config.is_g15c == 2u) ? g15s_core_mv[G15C_TOP_STATE]
                                                        : g15c_core_mv[G15C_TOP_STATE][0];
    }
    out->freq_f32_bits = freq_f32;
    out->effort = b->current_effort;
    return 0;
}

void agxw_g15_boot_read_stopped(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    const struct agxw_g15_boot_state *s;
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    out->magic = AGXW_G17_STOPPED_MAGIC;
    out->version = AGXW_G17_STOPPED_VERSION;
    out->size = (uint32_t)sizeof(*out);
    s = (b != NULL) ? (const struct agxw_g15_boot_state *)b->g15 : NULL;
    if (b == NULL || (!b->faulted && (s == NULL || s->has_fault_snapshot == 0u)))
    {
        out->flags = AGXW_G17_STOPPED_NOT_FAULTED;
        return;
    }
    if (!b->faulted)
        out->flags = AGXW_G17_STOPPED_LIVE;
    /* Copy captured 4-cluster GMMU fault banks + engine busy + job diag snapshot
     * before checking b->powered_off so they persist both across same-boot recovery
     * and after AgxwG17rLose() powers off SGX. */
    if (s != NULL)
    {
        for (uint32_t bank = 0u; bank < 4u; bank++)
        {
            out->slot[bank * 2u] = s->fault_status[bank];
            out->slot[bank * 2u + 1u] = s->fault_addr[bank];
            if (out->gmmu_fault_info == 0u && s->fault_status[bank] != 0u)
            {
                out->gmmu_bank = (uint64_t)bank;
                out->gmmu_fault_info = s->fault_status[bank];
                out->gmmu_fault_addr = s->fault_addr[bank];
            }
        }
        if ((s->first_fault_status & 1u) != 0u)
        {
            out->gmmu_bank = s->first_fault_bank;
            out->gmmu_fault_info = s->first_fault_status;
            out->gmmu_fault_addr = s->first_fault_addr;
        }
        else if (out->gmmu_fault_info == 0u)
        {
            /* Zero GMMU faults across all 16 banks: surface live SGX RT/SCS regs +
             * cp_descriptor cursors in slot[0..7] for stall diagnosis. */
            for (uint32_t i = 0u; i < 8u; i++)
                out->slot[i] = s->scs_regs[i];
        }
        out->slot[8] = s->hw_busy[0];
        out->slot[9] = s->hw_busy[1];
        out->slot[10] = s->diag_words[0] != 0u
                            ? s->diag_words[0]
                            : (((uint64_t)s->last_error_words[3] << 32) |
                               (uint64_t)s->last_error_words[2]);
        out->slot[11] = s->diag_words[1] != 0u
                            ? s->diag_words[1]
                            : (((uint64_t)s->last_error_words[5] << 32) |
                               (uint64_t)s->last_error_words[4]);
        out->event_producer[0] = ((uint64_t)s->error_events << 32) | (uint64_t)s->stage_events;
        out->event_producer[1] =
            ((uint64_t)s->last_error_words[1] << 32) | (uint64_t)s->last_error_words[0];
        out->event_producer[2] = s->diag_words[2] != 0u
                                     ? s->diag_words[2]
                                     : (((uint64_t)s->last_error_words[7] << 32) |
                                        (uint64_t)s->last_error_words[6]);
        out->event_producer[3] = s->diag_words[3] != 0u
                                     ? s->diag_words[3]
                                     : (((uint64_t)s->last_error_words[9] << 32) |
                                        (uint64_t)s->last_error_words[8]);
        out->selected_queue = s->diag_words[4];
        out->queue_enable = s->diag_words[5];
        out->queue_stamp = s->diag_words[6];
        out->queue_completed = s->diag_words[7];
    }
    if (b->powered_off)
    {
        out->flags = AGXW_G17_STOPPED_POWER_OFF;
        return;
    }
    out->cpu_control[0] = hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL);
    out->cpu_status[0] = hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_STATUS);
    {
        uint32_t reg_afr = (s != NULL && s->chip != NULL) ? s->chip->pmgr_afr : PMGR_AFR;
        uint32_t reg_gfx = (s != NULL && s->chip != NULL) ? s->chip->pmgr_gfx : PMGR_GFX;
        out->power[0] = reg_afr != 0u ? hw_r32(b, AGXW_G17_WINDOW_SGX, reg_afr) : 0u;
        out->power[1] = hw_r32(b, AGXW_G17_WINDOW_SGX, reg_gfx);
    }
    if (out->gmmu_fault_info == 0u)
    {
        out->gmmu_bank = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_BANK);
        out->gmmu_fault_info = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_STATUS);
        out->gmmu_fault_addr = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_ADDR) << 6;
    }
    if ((out->cpu_control[0] & ASC_RUN_BIT) != 0u)
        out->flags |= AGXW_G17_STOPPED_NOT_QUIESCED;
}

void agxw_g15_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    out->magic = AGXW_G17_STOPPED_MAGIC;
    out->version = AGXW_G17_STOPPED_VERSION;
    out->size = (uint32_t)sizeof(*out);
    out->flags = AGXW_G17_STOPPED_LIVE;
    if (b == NULL || !b->running || b->powered_off)
    {
        out->flags |= AGXW_G17_STOPPED_NOT_RUNNING;
        return;
    }
    out->cpu_control[0] = hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL);
    out->cpu_status[0] = hw_r32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_STATUS);
    {
        const struct agxw_g15_boot_state *s = (const struct agxw_g15_boot_state *)b->g15;
        uint32_t reg_afr = (s != NULL && s->chip != NULL) ? s->chip->pmgr_afr : PMGR_AFR;
        uint32_t reg_gfx = (s != NULL && s->chip != NULL) ? s->chip->pmgr_gfx : PMGR_GFX;
        out->power[0] = reg_afr != 0u ? hw_r32(b, AGXW_G17_WINDOW_SGX, reg_afr) : 0u;
        out->power[1] = hw_r32(b, AGXW_G17_WINDOW_SGX, reg_gfx);
        if (s != NULL)
        {
            for (uint32_t bank = 0u; bank < 4u; bank++)
            {
                out->slot[bank * 2u] = s->fault_status[bank];
                out->slot[bank * 2u + 1u] = s->fault_addr[bank];
            }
        }
        out->gmmu_bank = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_BANK);
        out->gmmu_fault_info = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_STATUS);
        out->gmmu_fault_addr = hw_r64(b, AGXW_G17_WINDOW_SGX, SGX_FAULT_ADDR) << 6;
    }
}

void agxw_g15_boot_copy_xray(const struct agxw_g17_boot *b, uint8_t *dst, size_t dst_cap)
{
    if (b == NULL || b->g15 == NULL || dst == NULL || dst_cap < 16u + 128u + 640u)
        return;
    const struct agxw_g15_boot_state *s = (const struct agxw_g15_boot_state *)b->g15;
    uint32_t max_cores = (s->chip != NULL)
                             ? (s->chip->num_clusters * s->chip->cores_per_cluster)
                             : ((b->config.is_g15c == 2u) ? 20u : 40u);
    if (max_cores > 40u)
        max_cores = 40u;
    uint32_t hdr[4] = { 0x59415258u /* 'XRAY' */, 0u, 16u, max_cores };
    memcpy(dst, hdr, sizeof(hdr));
    memcpy(dst + 16u, s->cdm_regs, sizeof(s->cdm_regs));
    memcpy(dst + 16u + sizeof(s->cdm_regs), s->usc_cdm, sizeof(s->usc_cdm));
}
