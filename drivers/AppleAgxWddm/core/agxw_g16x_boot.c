/* SPDX-License-Identifier: MIT */
/*
 * T6040 (M4 Pro, G16S) and T6041 (M4 Max, G16C) single-ASC merged-root
 * 26B123 GPU firmware startup, runtime transport, KSM queue registration,
 * TVB grow handling, and recovery handshake.
 *
 * Clean-room C11 port of public aurora-silicon/linux
 * drivers/gpu/drm/asahi/g17/{mod.rs,initdata.rs,initdata/v26b123.rs,
 * fw/initdata.rs,fw/initdata/v26b123.rs,fw/channels.rs,fw/variant.rs,port.rs},
 * hw/{t6040.rs,t6041.rs,t604x.rs,t8140.rs}, regs.rs
 * (GPL-2.0-only OR MIT, MIT option used).
 */
#include "agxw_g16x_boot.h"

#include <string.h>

#define PAGE_BYTES UINT64_C(0x4000)
#define TTB_VALID UINT64_C(1)
#define TTBAT_SLOTS 64u
#define RX_RING AGXW_G17_RX_RING

/* PMGR power domains inside SGX window (matching T604x / G17 SGX). */
#define SGX_PMGR_GPX 0xe80000u
#define SGX_PMGR_GFX 0xe80110u
#define PMGR_TARGET_MASK 0xfu
#define PMGR_ACTUAL_SHIFT 4u
#define PMGR_ACTUAL_MASK 0xfu
#define PMGR_PS_ACTIVE 0xfu
#define PMGR_PS_OFF 0x0u

/* SGX identity & KSM registers (regs.rs). */
#define SGX_ID_VERSION 0xd04000u
#define SGX_ID_COUNTS_1 0xd04010u
#define SGX_ID_COUNTS_2 0xd04014u
#define SGX_CORE_MASK_0 0xe01500u
#define SGX_CORE_MASK_1 0xe01504u
#define SGX_CORE_MASK_2 0xe01508u
#define SGX_HOST_IRQ_SUMMARY 0xe01000u
#define SGX_HOST_POWERED 0xfu

#define KSM_MAILBOX_TAG 0x4090u
#define KSM_MAILBOX_DATA 0x4098u
#define KSM_MAILBOX_FLAGS ((UINT64_C(1) << 42) | (UINT64_C(1) << 53))
#define KSM_SLOT_DESCRIPTOR UINT64_C(0x21008)
#define KSM_SLOT_TIMESTAMP UINT64_C(0x21020)
#define KSM_SELECT 0x103a8u
#define KSM_RUN_SET 0x21068u
#define KSM_RUN_CLEAR 0x21078u
#define KSM_RUNNING_LO 0x21038u
#define KSM_RUNNING_HI 0x21040u

/* ASC wrapper & standard v3/v4 mailbox registers (Role 0 / AGXW_G17_WINDOW_GFX). */
#define ASC_CPU_CONTROL 0x44u
#define ASC_CPU_STATUS 0x48u
#define ASC_CPU_RUN (1u << 4)
#define MBOX_A2I_CONTROL 0x110u
#define MBOX_I2A_CONTROL 0x114u
#define MBOX_A2I_SEND0 0x800u
#define MBOX_A2I_SEND1 0x808u
#define MBOX_I2A_RECV0 0x830u
#define MBOX_I2A_RECV1 0x838u
#define MBOX_FULL (1u << 16)
#define MBOX_EMPTY (1u << 17)

/* Handoff layout (handoff_lock = false, handoff_slot = 0xffffffff, handoff_unk2 = 0). */
#define HANDOFF_MAGIC_AP UINT64_C(0x4b1d000000000002)
#define HANDOFF_MAGIC_AP_OFF 0x28u
#define HANDOFF_SLOT_OFF 0x0cu

/* RTKit protocol constants. */
#define EP_MGMT 0x00u
#define EP_CRASHLOG 0x01u
#define EP_SYSLOG 0x02u
#define EP_DEBUG 0x03u
#define EP_IOREPORT 0x04u
#define EP_COREANALYTICS 0x07u
#define EP_OSLOG 0x08u
#define EP_TRACEKIT 0x0au
#define EP_FIRMWARE 0x20u
#define EP_DOORBELL 0x21u

#define MGMT_HELLO 1u
#define MGMT_HELLO_REPLY 2u
#define MGMT_IOP_PWR_ACK 7u
#define MGMT_EPMAP 8u
#define MGMT_AP_PWR 11u
#define BUFFER_REQUEST 1u
#define SYSLOG_LOG 5u
#define SYSLOG_INIT 8u
#define IOREPORT_ECHO_A 8u
#define IOREPORT_ECHO_B 12u
#define OSLOG_LOG 2u
#define POWER_ON 0x20u
#define RTKIT_MIN_VERSION 11u
#define RTKIT_MAX_VERSION 12u

#define MSG_TYPE_SHIFT 48u
#define MSG_INITDATA_ACK UINT64_C(0x09)
#define MSG_EVENTS (UINT64_C(0x42) << MSG_TYPE_SHIFT)
#define MSG_CONTROL_NOTIFY ((UINT64_C(0x84) << MSG_TYPE_SHIFT) | UINT64_C(0x11))

#define MGMT_TYPE(m) ((uint32_t)(((m) >> 52) & 0xffu))
#define OSLOG_TYPE(m) ((uint32_t)(((m) >> 56) & 0xffu))
#define IOVA44 ((UINT64_C(1) << 44) - 1u)
#define IOVA36 ((UINT64_C(1) << 36) - 1u)

/* Channel & ring geometry (g17/fw/initdata.rs & channels.rs). */
#define WORK_CHANNELS 12u
#define WORK_ENGINES 3u
#define WORK_PRIORITIES 4u
#define CONTROL_CHANNEL 12u
#define EVENT_CHANNEL 13u
#define TRACE_CHANNEL 14u
#define CHANNEL_15 15u
#define CONTROL_STATE_OFF (WORK_CHANNELS * 0x40u)
#define WORK_RING_SLOTS 256u
#define WORK_SLOT_SIZE 0x18u
#define DEVCTL_SLOTS 256u
#define DEVCTL_RECORD_SIZE 0x40u
#define EVENT_SLOTS 256u
#define TRACE_SLOTS 512u
#define STATS_SLOTS 256u
#define EVENT_RECORD_SIZE 0x48u
#define REPORT_DRAIN_BUDGET 128u

/* Status A ring offsets (g17/fw/initdata.rs::status). */
#define STATUS_EVENT_STATE 0x40u
#define STATUS_LOG_STATE 0x80u
#define STATUS_TRACE_STATE 0x240u
#define STATUS_STATS_STATE 0x280u
#define STATUS_EVENT_RING 0x2c0u
#define STATUS_LOG_RING 0x4ac0u
#define STATUS_UNK_2D2C0 0x2d2c0u
#define STATUS_TRACE_RING 0xa6ac0u
#define STATUS_STATS_RING 0xafac0u

/* Event tags & DeviceControl opcodes (g17/fw/channels.rs). */
#define EVENT_TAG_STAMP 1u
#define EVENT_TAG_RESTART 4u
#define EVENT_TAG_TVB_GROW 6u
#define EVENT_TAG_CHANNEL_ERROR 7u
#define DEVCTL_OP_TVB_GROW_REPLY 0x08u
#define DEVCTL_OP_CHANNEL_ERROR_ACK 0x09u
#define DEVCTL_OP_IDLE_POWER_OFF 0x0au

/* 26B123 RegisterTable & GPTBAT constants (g17/fw/initdata/v26b123.rs). */
#define REG_MAP_SLOTS_26B123 60u
#define GPTBAT_PHYS UINT64_C(0x288d60000)
#define GPTBAT_SIZE 0x8000u

/* Timeouts (microseconds). */
#define POWER_WAIT_US 5000u
#define POWER_STEP_US 1u
#define TX_BOOT_US 12000000u
#define TX_RUN_US 1500000u
#define TX_STEP_US 100u
#define RTKIT_WAIT_US 25000000u
#define RTKIT_STEP_US 500u
#define INIT_STATUS_WAIT_US 5000000u
#define INIT_STATUS_STEP_US 1000u
#define STOP_WAIT_US 2500000u
#define STOP_STEP_US 1000u
#define RECOVER_HALT_US 2000000u
#define RECOVER_RESET_US 5000000u

/* Strict-alignment safe little-endian helpers. */
static void put16_le(uint8_t *p, size_t off, uint16_t v)
{
    p[off + 0] = (uint8_t)(v & 0xffu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put32_le(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0] = (uint8_t)(v & 0xffu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xffu);
    p[off + 2] = (uint8_t)((v >> 16) & 0xffu);
    p[off + 3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put64_le(uint8_t *p, size_t off, uint64_t v)
{
    put32_le(p, off, (uint32_t)(v & UINT32_MAX));
    put32_le(p, off + 4u, (uint32_t)(v >> 32));
}

static uint32_t ld32_a(const uint8_t *p, size_t off)
{
    return *(const volatile uint32_t *)(p + off);
}

static uint64_t ld64_a(const uint8_t *p, size_t off)
{
    return *(const volatile uint64_t *)(p + off);
}

static void st32_a(uint8_t *p, size_t off, uint32_t v)
{
    *(volatile uint32_t *)(p + off) = v;
}

static void st64_a(uint8_t *p, size_t off, uint64_t v)
{
    *(volatile uint64_t *)(p + off) = v;
}

static void barrier(const struct agxw_g17_boot *b)
{
    if (b->ops.barrier)
        b->ops.barrier(b->ops.context);
}

static void clean_poc(const struct agxw_g17_boot *b, const void *ptr, size_t len)
{
    if (b->ops.clean_poc && ptr != NULL && len != 0u)
        b->ops.clean_poc(b->ops.context, ptr, len);
}

static void sleep_us(const struct agxw_g17_boot *b, uint32_t us)
{
    if (b->ops.sleep_us)
        b->ops.sleep_us(b->ops.context, us);
}

static void stall_us(const struct agxw_g17_boot *b, uint32_t us)
{
    if (b->ops.stall_us)
        b->ops.stall_us(b->ops.context, us);
    else
        sleep_us(b, us);
}

static uint64_t ticks(const struct agxw_g17_boot *b)
{
    return b->ops.counter ? b->ops.counter(b->ops.context) : 0u;
}

static uint32_t ticks_per_us(const struct agxw_g17_boot *b)
{
    return b->ticks_per_us != 0u ? b->ticks_per_us : 24u;
}

static uint32_t rd32(const struct agxw_g17_boot *b, uint32_t win, uint32_t off)
{
    return b->ops.read32(b->ops.context, win, off);
}

static void wr32(const struct agxw_g17_boot *b, uint32_t win, uint32_t off, uint32_t v)
{
    b->ops.write32(b->ops.context, win, off, v);
}

static uint64_t rd64(const struct agxw_g17_boot *b, uint32_t win, uint32_t off)
{
    return b->ops.read64(b->ops.context, win, off);
}

static void wr64(const struct agxw_g17_boot *b, uint32_t win, uint32_t off, uint64_t v)
{
    b->ops.write64(b->ops.context, win, off, v);
}

struct agxw_g16x_boot_state *agxw_g16x_state(struct agxw_g17_boot *b)
{
    return (b != NULL && b->config.is_g16x != 0u) ? (struct agxw_g16x_boot_state *)b->g16x : NULL;
}

const struct agxw_g16x_boot_state *agxw_g16x_state_const(const struct agxw_g17_boot *b)
{
    return (b != NULL && b->config.is_g16x != 0u) ? (const struct agxw_g16x_boot_state *)b->g16x
                                                  : NULL;
}

/* ---------------- Register Windows (hw/t6040.rs, hw/t6041.rs) ---------------- */

struct g16x_reg_window {
    uint16_t slot;
    uint16_t instances;
    uint32_t size;
    uint32_t unk_20;
    uint64_t phys;
    uint64_t va_offset; /* relative to AGXW_G16X_MMIO_APERTURE */
    uint64_t unk_18;
    uint64_t phys_stride;
};

static const struct g16x_reg_window g16x_t6040_windows[25] = {
    {0, 1, 0x4000, 2, UINT64_C(0x502414000), UINT64_C(0x200000), 0, 0},
    {3, 4, 0x18000, 2, UINT64_C(0x2201c4000), UINT64_C(0x208000), 0, UINT64_C(0x2000000)},
    {4, 1, 0x4000, 0, UINT64_C(0x50244c000), UINT64_C(0x26c000), 0, 0},
    {9, 1, 0x4000, 2, UINT64_C(0x5003d0000), UINT64_C(0x274000), 0, 0},
    {10, 1, 0x4000, 0, UINT64_C(0x5003c0000), UINT64_C(0x27c000), 0, 0},
    {11, 1, 0x4000, 2, UINT64_C(0x5003d8000), UINT64_C(0x284000), 0, 0},
    {12, 1, 0x4000, 2, UINT64_C(0x48565c000), UINT64_C(0x28c000), 0, 0},
    {14, 1, 0x10000, 0, UINT64_C(0x500400000), UINT64_C(0x294000), 0, 0},
    {15, 1, 0x4000, 0, UINT64_C(0x50cdc0000), UINT64_C(0x2a8000), 0, 0},
    {17, 1, 0x21400, 2, UINT64_C(0x288000000), UINT64_C(0x2b0000), 0, 0},
    {20, 4, 0x40000, 2, UINT64_C(0x28b000000), UINT64_C(0x2d8000), 0, UINT64_C(0x200000)},
    {22, 1, 0x8000, 2, UINT64_C(0x289000000), UINT64_C(0x3dc000), 0, 0},
    {26, 1, 0x8000, 2, UINT64_C(0x288d04000), UINT64_C(0x3e8000), UINT64_C(0xd04000), 0},
    {28, 1, 0x8000, 2, UINT64_C(0x288d58000), UINT64_C(0x3f4000), UINT64_C(0xd58000), 0},
    {29, 1, 0x4000, 2, UINT64_C(0x288d10000), UINT64_C(0x400000), UINT64_C(0xd10000), 0},
    {31, 1, 0x4000, 2, UINT64_C(0x288d40000), UINT64_C(0x408000), UINT64_C(0xd40000), 0},
    {32, 1, 0x20000, 2, UINT64_C(0x288d60000), UINT64_C(0x410000), UINT64_C(0xd60000), 0},
    {33, 1, 0x4000, 2, UINT64_C(0x288d44000), UINT64_C(0x434000), UINT64_C(0xd44000), 0},
    {34, 1, 0x200, 2, UINT64_C(0x288d4c000), UINT64_C(0x43c000), UINT64_C(0xd4c000), 0},
    {35, 1, 0x4000, 2, UINT64_C(0x288e00000), UINT64_C(0x444000), UINT64_C(0xe00000), 0},
    {37, 1, 0x4000, 2, UINT64_C(0x288e40000), UINT64_C(0x44c000), UINT64_C(0xe40000), 0},
    {39, 1, 0x8000, 2, UINT64_C(0x288e08000), UINT64_C(0x454000), 0, 0},
    {40, 1, 0x4000, 2, UINT64_C(0x288e1c000), UINT64_C(0x460000), UINT64_C(0xe1c000), 0},
    {41, 1, 0x4000, 2, UINT64_C(0x288e1f800), UINT64_C(0x46b800), 0, 0},
    {43, 1, 0x58, 2, UINT64_C(0x288e60000), UINT64_C(0x474000), UINT64_C(0xe60000), 0},
};

static const struct g16x_reg_window g16x_t6041_windows[25] = {
    {0, 1, 0x4000, 2, UINT64_C(0x502414000), UINT64_C(0x200000), 0, 0},
    {3, 8, 0x18000, 2, UINT64_C(0x2201c4000), UINT64_C(0x208000), 0, UINT64_C(0x2000000)},
    {4, 1, 0x4000, 0, UINT64_C(0x50244c000), UINT64_C(0x2cc000), 0, 0},
    {9, 1, 0x4000, 2, UINT64_C(0x5003d0000), UINT64_C(0x2d4000), 0, 0},
    {10, 1, 0x4000, 0, UINT64_C(0x5003c0000), UINT64_C(0x2dc000), 0, 0},
    {11, 1, 0x4000, 2, UINT64_C(0x5003d8000), UINT64_C(0x2e4000), 0, 0},
    {12, 1, 0x4000, 2, UINT64_C(0x48565c000), UINT64_C(0x2ec000), 0, 0},
    {14, 1, 0x10000, 0, UINT64_C(0x500400000), UINT64_C(0x2f4000), 0, 0},
    {15, 1, 0x4000, 0, UINT64_C(0x50cdc0000), UINT64_C(0x308000), 0, 0},
    {17, 1, 0x21400, 2, UINT64_C(0x288000000), UINT64_C(0x310000), 0, 0},
    {20, 4, 0x40000, 2, UINT64_C(0x28b000000), UINT64_C(0x338000), 0, UINT64_C(0x200000)},
    {22, 1, 0x8000, 2, UINT64_C(0x289000000), UINT64_C(0x43c000), 0, 0},
    {26, 1, 0x8000, 2, UINT64_C(0x288d04000), UINT64_C(0x448000), UINT64_C(0xd04000), 0},
    {28, 1, 0x8000, 2, UINT64_C(0x288d58000), UINT64_C(0x454000), UINT64_C(0xd58000), 0},
    {29, 1, 0x4000, 2, UINT64_C(0x288d10000), UINT64_C(0x460000), UINT64_C(0xd10000), 0},
    {31, 1, 0x4000, 2, UINT64_C(0x288d40000), UINT64_C(0x468000), UINT64_C(0xd40000), 0},
    {32, 1, 0x20000, 2, UINT64_C(0x288d60000), UINT64_C(0x470000), UINT64_C(0xd60000), 0},
    {33, 1, 0x4000, 2, UINT64_C(0x288d44000), UINT64_C(0x494000), UINT64_C(0xd44000), 0},
    {34, 1, 0x200, 2, UINT64_C(0x288d4c000), UINT64_C(0x49c000), UINT64_C(0xd4c000), 0},
    {35, 1, 0x4000, 2, UINT64_C(0x288e00000), UINT64_C(0x4a4000), UINT64_C(0xe00000), 0},
    {37, 1, 0x4000, 2, UINT64_C(0x288e40000), UINT64_C(0x4ac000), UINT64_C(0xe40000), 0},
    {39, 1, 0x8000, 2, UINT64_C(0x288e08000), UINT64_C(0x4b4000), 0, 0},
    {40, 1, 0x4000, 2, UINT64_C(0x288e1c000), UINT64_C(0x4c0000), UINT64_C(0xe1c000), 0},
    {41, 1, 0x4000, 2, UINT64_C(0x288e1f800), UINT64_C(0x4cb800), 0, 0},
    {43, 1, 0x58, 2, UINT64_C(0x288e60000), UINT64_C(0x4d4000), UINT64_C(0xe60000), 0},
};

/* 26B123 RegisterTable slot remap (g17/fw/initdata/v26b123.rs::register_slot). */
static int remap_reg_slot_26b123(uint32_t old_slot)
{
    switch (old_slot) {
    case 0:
    case 3:
    case 4:
    case 9:
    case 10:
    case 11:
    case 12:
    case 14:
    case 15:
    case 17:
    case 20:
    case 22:
        return (int)old_slot;
    case 26:
        return 31;
    case 28:
        return 33;
    case 29:
        return 34;
    case 31:
        return 36;
    case 32:
        return 37;
    case 33:
        return 38;
    case 34:
        return 39;
    case 35:
        return 40;
    case 37:
        return 42;
    case 39:
        return 44;
    case 40:
        return 45;
    case 41:
        return 46;
    case 43:
        return 48;
    default:
        return -1;
    }
}

static const uint8_t g16x_shared_slots_26b123[] = {
    0,  2,  3,  5,  6,  7,  8,  9,  11, 12, 17, 20, 22, 25, 26, 27, 31, 32, 33,
    34, 35, 36, 37, 38, 39, 40, 42, 43, 44, 45, 46, 47, 48, 52, 53, 54, 55, 58,
};

struct g16x_aon_sensor {
    uint32_t key_be;
    uint32_t selector;
    uint32_t config;
};

static const struct g16x_aon_sensor g16x_t6040_aon[3] = {
    {0x67305452u, 0x006b0001u, 0x1401u}, /* "g0TR" */
    {0x67315452u, 0x00b50001u, 0x1401u}, /* "g1TR" */
    {0x72305452u, 0x00c10001u, 0x1401u}, /* "r0TR" */
};

static const struct g16x_aon_sensor g16x_t6041_aon[5] = {
    {0x67305452u, 0x00c20001u, 0x1401u}, /* "g0TR" */
    {0x67315452u, 0x00970001u, 0x1401u}, /* "g1TR" */
    {0x67325452u, 0x00920001u, 0x1401u}, /* "g2TR" */
    {0x67335452u, 0x00c70001u, 0x1401u}, /* "g3TR" */
    {0x72305452u, 0x012c0001u, 0x1401u}, /* "r0TR" */
};

/* ---------------- Channel Indexing Helpers ---------------- */

static uint32_t work_slot_index(uint32_t channel)
{
    uint32_t engine = channel % WORK_ENGINES;
    uint32_t priority = channel / WORK_ENGINES;
    return engine * WORK_PRIORITIES + (WORK_PRIORITIES - 1u - priority);
}

static uint32_t work_state_offset(uint32_t channel)
{
    return work_slot_index(channel) * 0x40u;
}

static uint32_t work_ring_offset(uint32_t channel)
{
    return AGXW_G16X_BUNDLE_WORK_RINGS + work_slot_index(channel) * AGXW_G16X_BUNDLE_WORK_RING_SIZE;
}

static uint32_t work_channel_index(uint32_t data_master, uint8_t priority)
{
    return (uint32_t)priority * WORK_ENGINES + data_master;
}

/* ---------------- Error / Stop Helpers ---------------- */

static void stop_cpu_request(struct agxw_g17_boot *b)
{
    if (b->roles[0].cpu_started) {
        uint32_t ctrl = rd32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL);
        wr32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL, ctrl & ~ASC_CPU_RUN);
        b->trace.cpu_stop_requested_mask |= 1u;
    }
}

static int fail(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    if (b->trace.status == 0) {
        b->trace.status = status;
        b->trace.failed_stage = b->trace.stage;
        b->trace.detail = detail;
    }
    b->faulted = 1u;
    b->running = 0u;
    stop_cpu_request(b);
    if (b->roles[0].cpu_started)
        b->trace.retained = 1u;
    return status;
}

/* ---------------- PMGR Power Helpers ---------------- */

static int power_domain_set(struct agxw_g17_boot *b, uint32_t reg, uint32_t target)
{
    uint32_t v = rd32(b, AGXW_G17_WINDOW_SGX, reg);
    uint64_t start = ticks(b);
    uint64_t limit = (uint64_t)POWER_WAIT_US * ticks_per_us(b);
    wr32(b, AGXW_G17_WINDOW_SGX, reg, (v & ~PMGR_TARGET_MASK) | (target & PMGR_TARGET_MASK));
    for (uint32_t i = 0; i < 10000u; i++) {
        uint32_t cur = rd32(b, AGXW_G17_WINDOW_SGX, reg);
        if (((cur >> PMGR_ACTUAL_SHIFT) & PMGR_ACTUAL_MASK) == target)
            return 0;
        if (b->ops.counter && (ticks(b) - start) >= limit)
            break;
        stall_us(b, POWER_STEP_US);
    }
    return fail(b, AGXW_G17_BOOT_ERR_POWER, ((uint64_t)reg << 32) | target);
}

/* ---------------- Single-ASC Mailbox & RTKit Transport ---------------- */

static int mbox_send(struct agxw_g17_boot *b, uint8_t ep, uint64_t msg)
{
    uint64_t start = ticks(b);
    uint64_t wait_us = b->running ? TX_RUN_US : TX_BOOT_US;
    uint64_t limit = wait_us * ticks_per_us(b);
    uint32_t max_iters = b->running ? 150000u : 1200000u;

    for (uint32_t i = 0; i < max_iters; i++) {
        if ((rd32(b, AGXW_G17_WINDOW_GFX, MBOX_A2I_CONTROL) & MBOX_FULL) == 0u) {
            wr64(b, AGXW_G17_WINDOW_GFX, MBOX_A2I_SEND0, msg);
            wr64(b, AGXW_G17_WINDOW_GFX, MBOX_A2I_SEND1, (uint64_t)ep);
            b->trace.role[0].sent++;
            return 0;
        }
        if (b->ops.counter && (ticks(b) - start) >= limit)
            break;
        sleep_us(b, TX_STEP_US);
    }
    return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT, ((uint64_t)ep << 56) | (msg & UINT64_C(0x00ffffffffffffff)));
}

static void mbox_rx_fill(struct agxw_g17_boot *b)
{
    struct agxw_g17_role *r = &b->roles[0];
    while (r->rx.count < RX_RING) {
        uint64_t lo = 0u, hi = 0u;
        if (b->ops.rx_pop != NULL) {
            if (!b->ops.rx_pop(b->ops.context, 0u, &lo, &hi))
                break;
        } else {
            if ((rd32(b, AGXW_G17_WINDOW_GFX, MBOX_I2A_CONTROL) & MBOX_EMPTY) != 0u)
                break;
            lo = rd64(b, AGXW_G17_WINDOW_GFX, MBOX_I2A_RECV0);
            hi = rd64(b, AGXW_G17_WINDOW_GFX, MBOX_I2A_RECV1);
        }
        uint32_t tail = (r->rx.head + r->rx.count) % RX_RING;
        r->rx.payload[tail] = lo;
        r->rx.endpoint[tail] = (uint8_t)(hi & 0xffu);
        r->rx.count++;
        b->trace.role[0].received++;
    }
}

static int rtkit_handle_message(struct agxw_g17_boot *b, uint8_t ep, uint64_t msg)
{
    struct agxw_g17_role *r = &b->roles[0];
    struct agxw_g17_role_trace *rt = &b->trace.role[0];

    if (ep == EP_MGMT) {
        uint32_t mtype = MGMT_TYPE(msg);
        if (mtype == MGMT_HELLO) {
            uint32_t min_v = (uint32_t)(msg & 0xffffu);
            uint32_t max_v = (uint32_t)((msg >> 16) & 0xffffu);
            uint32_t ver = max_v < RTKIT_MAX_VERSION ? max_v : RTKIT_MAX_VERSION;
            if (ver < min_v || ver < RTKIT_MIN_VERSION)
                return fail(b, AGXW_G17_BOOT_ERR_PROTOCOL, msg);
            rt->hello = msg;
            rt->version = ver;
            r->hello_done = 1u;
            return mbox_send(b, EP_MGMT,
                             ((uint64_t)MGMT_HELLO_REPLY << 52) | ((uint64_t)ver << 16) | ver);
        }
        if (mtype == MGMT_EPMAP) {
            uint32_t base = (uint32_t)((msg >> 32) & 0x7u);
            uint32_t bitmap = (uint32_t)(msg & UINT32_MAX);
            uint32_t last = (uint32_t)((msg >> 51) & 1u);
            rt->endpoint_bitmap[base] |= bitmap;
            rt->epmap_messages++;
            int rc = mbox_send(b, EP_MGMT,
                               ((uint64_t)MGMT_EPMAP << 52) | ((uint64_t)base << 32) |
                                   (last ? (UINT64_C(1) << 51) : 0u));
            if (rc != 0)
                return rc;
            if (last) {
                r->epmap_done = 1u;
                /* Start system endpoints present in bitmap[0]. */
                static const uint8_t sys_eps[] = {EP_CRASHLOG, EP_SYSLOG, EP_DEBUG,
                                                  EP_IOREPORT, EP_COREANALYTICS, EP_OSLOG,
                                                  EP_TRACEKIT};
                for (size_t i = 0; i < sizeof(sys_eps); i++) {
                    if ((rt->endpoint_bitmap[0] & (1u << sys_eps[i])) != 0u) {
                        rc = mbox_send(b, EP_MGMT,
                                       ((uint64_t)5u << 52) | ((uint64_t)sys_eps[i] << 32) | 2u);
                        if (rc != 0)
                            return rc;
                    }
                }
                /* Request IOP power ON (type 6, state 0x20). */
                return mbox_send(b, EP_MGMT, ((uint64_t)6u << 52) | POWER_ON);
            }
            return 0;
        }
        if (mtype == MGMT_IOP_PWR_ACK) {
            r->iop_ack = 1u;
            /* Request AP power ON (type 7 -> reply type 11, or directly send type 11). */
            return mbox_send(b, EP_MGMT, ((uint64_t)MGMT_AP_PWR << 52) | POWER_ON);
        }
        if (mtype == MGMT_AP_PWR) {
            r->ap_ack = 1u;
            return 0;
        }
        return 0;
    }

    if (ep == EP_CRASHLOG || ep == EP_SYSLOG || ep == EP_IOREPORT || ep == EP_OSLOG ||
        ep == EP_TRACEKIT || ep == EP_COREANALYTICS || ep == EP_DEBUG) {
        uint32_t mtype = (ep == EP_OSLOG) ? OSLOG_TYPE(msg) : MGMT_TYPE(msg);
        if (ep == EP_CRASHLOG && mtype == BUFFER_REQUEST) {
            uint64_t pages = (msg >> 44) & 0xffu;
            uint64_t addr = msg & IOVA44;
            if (addr == 0u && pages != 0u && b->ops.alloc_dma != NULL) {
                uint64_t phys = 0u;
                if (b->ops.alloc_dma(b->ops.context, 0u, ep, pages * 0x1000u, &phys) != 0)
                    return fail(b, AGXW_G17_BOOT_ERR_DMA, msg);
                addr = phys & IOVA44;
            }
            rt->crashlog_request = addr;
            return mbox_send(b, ep, ((uint64_t)BUFFER_REQUEST << 52) | (pages << 44) | addr);
        }
        if (ep == EP_CRASHLOG && mtype != BUFFER_REQUEST) {
            rt->crashed = 1u;
            return fail(b, AGXW_G17_BOOT_ERR_CRASHED, msg);
        }
        if (ep == EP_SYSLOG) {
            if (mtype == BUFFER_REQUEST) {
                uint64_t pages = (msg >> 44) & 0xffu;
                uint64_t addr = msg & IOVA44;
                if (addr == 0u && pages != 0u && b->ops.alloc_dma != NULL) {
                    uint64_t phys = 0u;
                    if (b->ops.alloc_dma(b->ops.context, 0u, ep, pages * 0x1000u, &phys) != 0)
                        return fail(b, AGXW_G17_BOOT_ERR_DMA, msg);
                    addr = phys & IOVA44;
                }
                return mbox_send(b, ep, ((uint64_t)BUFFER_REQUEST << 52) | (pages << 44) | addr);
            }
            if (mtype == SYSLOG_LOG || mtype == SYSLOG_INIT)
                return mbox_send(b, ep, msg);
            return 0;
        }
        if (ep == EP_IOREPORT) {
            if (mtype == BUFFER_REQUEST) {
                uint64_t pages = (msg >> 44) & 0xffu;
                uint64_t addr = msg & IOVA44;
                if (addr == 0u && pages != 0u && b->ops.alloc_dma != NULL) {
                    uint64_t phys = 0u;
                    if (b->ops.alloc_dma(b->ops.context, 0u, ep, pages * 0x1000u, &phys) != 0)
                        return fail(b, AGXW_G17_BOOT_ERR_DMA, msg);
                    addr = phys & IOVA44;
                }
                return mbox_send(b, ep, ((uint64_t)BUFFER_REQUEST << 52) | (pages << 44) | addr);
            }
            if (mtype == IOREPORT_ECHO_A || mtype == IOREPORT_ECHO_B)
                return mbox_send(b, ep, msg);
            return 0;
        }
        if (ep == EP_OSLOG) {
            if (mtype == BUFFER_REQUEST) {
                uint64_t bytes_req = (msg >> 36) & 0xfffffu;
                uint64_t addr = msg & IOVA36;
                if (addr == 0u && bytes_req != 0u && b->ops.alloc_dma != NULL) {
                    uint64_t phys = 0u;
                    if (b->ops.alloc_dma(b->ops.context, 0u, ep, bytes_req, &phys) != 0)
                        return fail(b, AGXW_G17_BOOT_ERR_DMA, msg);
                    addr = phys & IOVA36;
                }
                return mbox_send(b, ep, ((uint64_t)BUFFER_REQUEST << 56) | (bytes_req << 36) | addr);
            }
            if (mtype == OSLOG_LOG)
                return mbox_send(b, ep, msg);
            return 0;
        }
        if (mtype == BUFFER_REQUEST) {
            uint64_t pages = (msg >> 44) & 0xffu;
            uint64_t addr = msg & IOVA44;
            if (addr == 0u && pages != 0u && b->ops.alloc_dma != NULL) {
                uint64_t phys = 0u;
                if (b->ops.alloc_dma(b->ops.context, 0u, ep, pages * 0x1000u, &phys) != 0)
                    return fail(b, AGXW_G17_BOOT_ERR_DMA, msg);
                addr = phys & IOVA44;
            }
            return mbox_send(b, ep, ((uint64_t)BUFFER_REQUEST << 52) | (pages << 44) | addr);
        }
        return 0;
    }

    if (ep == EP_FIRMWARE) {
        if ((msg >> MSG_TYPE_SHIFT) == MSG_INITDATA_ACK) {
            r->acked = 1u;
            rt->initdata_acked = 1u;
            return 0;
        }
        if (msg == MSG_EVENTS) {
            b->trace.reports_drained++;
            return 0;
        }
        if (rt->app_count < AGXW_G17_TRACE_APP_MESSAGES) {
            rt->app[rt->app_count] = msg;
            rt->app_endpoint[rt->app_count] = ep;
            rt->app_count++;
        }
        return 0;
    }

    return 0;
}

static int mbox_service(struct agxw_g17_boot *b)
{
    struct agxw_g17_role *r = &b->roles[0];
    mbox_rx_fill(b);
    while (r->rx.count > 0u) {
        uint64_t lo = r->rx.payload[r->rx.head];
        uint8_t ep = r->rx.endpoint[r->rx.head];
        r->rx.head = (r->rx.head + 1u) % RX_RING;
        r->rx.count--;
        int rc = rtkit_handle_message(b, ep, lo);
        if (rc != 0)
            return rc;
    }
    return 0;
}

/* ---------------- Kernel VA & Buffer Allocation ---------------- */

enum g16x_mem_class {
    G16X_MEM_FW_SHARED_RW = 0,
    G16X_MEM_FW_PRIV_RW = 1,
    G16X_MEM_GPU_SHARED_RW = 2,
    G16X_MEM_FW_MMIO = 3
};

static uint8_t *buf_u8(const struct agxw_g17_buffer *buf)
{
    return (uint8_t *)buf->cpu;
}

static size_t buf_bytes(const struct agxw_g17_buffer *buf)
{
    return (size_t)buf->page_count * (size_t)PAGE_BYTES;
}

static struct ntasi_agx_uat_prot g16x_prot_for_class(uint32_t mem_class)
{
    switch (mem_class) {
    case G16X_MEM_FW_SHARED_RW:
        return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 2, 0, 0};
    case G16X_MEM_FW_PRIV_RW:
        return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 0, 0, 0};
    case G16X_MEM_GPU_SHARED_RW:
        return (struct ntasi_agx_uat_prot){1, 2, 1, 0, 2, 0, 1};
    default: /* G16X_MEM_FW_MMIO */
        return (struct ntasi_agx_uat_prot){1, 1, 1, 0, 1, 0, 0};
    }
}

static int map_contiguous_pages(struct agxw_g17_boot *b, uint64_t va, uint64_t phys,
                                uint32_t pages, uint32_t mem_class)
{
    struct ntasi_agx_uat_prot prot = g16x_prot_for_class(mem_class);
    uint64_t chunk_phys[64];
    uint32_t done = 0u;
    while (done < pages) {
        uint32_t n = pages - done;
        if (n > 64u)
            n = 64u;
        for (uint32_t i = 0u; i < n; i++)
            chunk_phys[i] = phys + (uint64_t)(done + i) * PAGE_BYTES;
        int rc = agxw_kernel_uat_map_pages(&b->mapper, va + (uint64_t)done * PAGE_BYTES,
                                           chunk_phys, n, &prot, b->journal,
                                           AGXW_G17_MAX_OBJECT_PAGES);
        if (rc != 0)
            return fail(b, AGXW_G17_BOOT_ERR_UAT, va + (uint64_t)done * PAGE_BYTES);
        done += n;
    }
    return 0;
}

static int map_buffer_pages(struct agxw_g17_boot *b, uint64_t va,
                            const struct agxw_g17_buffer *buf, uint32_t mem_class)
{
    struct ntasi_agx_uat_prot prot = g16x_prot_for_class(mem_class);
    int rc = agxw_kernel_uat_map_pages(&b->mapper, va, buf->pages, buf->page_count, &prot,
                                       b->journal, AGXW_G17_MAX_OBJECT_PAGES);
    if (rc != 0)
        return fail(b, AGXW_G17_BOOT_ERR_UAT, va);
    return 0;
}

int agxw_g16x_boot_alloc_high(struct agxw_g17_boot *b, uint64_t bytes, uint64_t *va_out)
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(b);
    if (st == NULL || va_out == NULL || bytes == 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    uint64_t aligned = (bytes + PAGE_BYTES - 1u) & ~(PAGE_BYTES - 1u);
    if (st->dynamic_next + aligned + PAGE_BYTES > AGXW_G16X_DYNAMIC_HIGH_END)
        return AGXW_G17_BOOT_ERR_GRAPH;
    *va_out = st->dynamic_next;
    st->dynamic_next += aligned + PAGE_BYTES; /* 16 KiB guard page */
    return 0;
}

static int alloc_and_map_obj(struct agxw_g17_boot *b, uint32_t obj_id, uint64_t bytes,
                             uint64_t va, uint32_t mem_class, struct agxw_g17_buffer *buf)
{
    uint32_t pages = (uint32_t)((bytes + PAGE_BYTES - 1u) / PAGE_BYTES);
    int rc = b->config.graph_ops.allocate(b->config.graph_ops.context, obj_id, pages, buf);
    if (rc != 0 || buf->cpu == NULL || buf->pages == NULL || buf->page_count < pages)
        return fail(b, AGXW_G17_BOOT_ERR_GRAPH, ((uint64_t)obj_id << 32) | pages);
    memset(buf->cpu, 0, (size_t)pages * (size_t)PAGE_BYTES);
    return map_buffer_pages(b, va, buf, mem_class);
}

static int alloc_dynamic_obj(struct agxw_g17_boot *b, uint32_t obj_id, uint64_t bytes,
                             uint32_t mem_class, struct agxw_g17_buffer *buf, uint64_t *va_out)
{
    uint64_t va = 0u;
    int rc = agxw_g16x_boot_alloc_high(b, bytes, &va);
    if (rc != 0)
        return fail(b, rc, obj_id);
    rc = alloc_and_map_obj(b, obj_id, bytes, va, mem_class, buf);
    if (rc != 0)
        return rc;
    *va_out = va;
    return 0;
}

/* ---------------- 26B123 InitData Materialization (MIT-clean) ---------------- */

static void write_level_descriptor(uint8_t *dst, uint32_t level, uint32_t ias, uint32_t oas)
{
    uint32_t index_shift = 14u + (2u - level) * 11u;
    uint32_t index_bits = (level == 0u) ? (ias - index_shift) : 11u;
    uint64_t entries = UINT64_C(1) << index_bits;
    uint64_t phys_mask = ((UINT64_C(1) << oas) - 1u) & ~(PAGE_BYTES - 1u);
    uint64_t index_mask = (entries - 1u) << index_shift;

    dst[0] = 8u;
    dst[1] = 14u;
    dst[2] = 14u;
    dst[3] = (uint8_t)index_shift;
    put16_le(dst, 4u, (uint16_t)entries);
    put16_le(dst, 6u, (uint16_t)PAGE_BYTES);
    put64_le(dst, 8u, 1u);
    put64_le(dst, 16u, phys_mask);
    put64_le(dst, 24u, index_mask);
}

static void init_merged_root_26b123(uint8_t *dst, uint64_t region_a_va, uint64_t region_c_va,
                                    uint64_t main_config_va, uint64_t status_a_va,
                                    uint64_t status_b_va, uint64_t power_state_va,
                                    uint64_t config_va, uint32_t is_27_3)
{
    /* SecondaryRoot::merged with INTERFACE_VERSION:
     *   macOS 27.2 (26B123):        {0x04c0, 0x8398, 0x6339, 0x0c8b}
     *   macOS 27.3 (26C60/26C62):   {0x04c0, 0x839c, 0x6339, 0x0c8b}
     */
    put16_le(dst, 0x00u, 0x04c0u);
    put16_le(dst, 0x02u, is_27_3 ? 0x839cu : 0x8398u);
    put16_le(dst, 0x04u, 0x6339u);
    put16_le(dst, 0x06u, 0x0c8bu);
    put64_le(dst, 0x08u, region_a_va);
    put64_le(dst, 0x10u, 0u);
    put64_le(dst, 0x18u, main_config_va);
    put64_le(dst, 0x20u, region_c_va);
    put32_le(dst, 0x28u, 0u); /* Role::Primary */
    put32_le(dst, 0x2cu, 1u);
    put16_le(dst, 0x30u, (uint16_t)PAGE_BYTES);
    dst[0x32u] = 14u;
    dst[0x33u] = 3u;
    write_level_descriptor(dst + 0x34u, 0u, 42u, 42u);
    write_level_descriptor(dst + 0x54u, 1u, 42u, 42u);
    write_level_descriptor(dst + 0x74u, 2u, 42u, 42u);
    put64_le(dst, 0xa8u, status_a_va);
    put64_le(dst, 0xb0u, status_b_va);
    put64_le(dst, 0xb8u, power_state_va);
    put64_le(dst, 0xc0u, config_va);
}

static void write_channel_entry(uint8_t *dst, uint64_t q0, uint64_t q1, uint64_t q2, uint64_t q3)
{
    put64_le(dst, 0x00u, q0);
    put64_le(dst, 0x08u, q1);
    put64_le(dst, 0x10u, q2);
    put64_le(dst, 0x18u, q3);
}

static void init_main_config_26b123(uint8_t *dst, const struct agxw_g16x_boot_state *st)
{
    uint64_t main_va = st->bundle_va + AGXW_G16X_BUNDLE_MAIN_CONFIG;
    uint64_t grid_va = st->cluster_va;
    uint64_t status_a_va = st->cluster_va + AGXW_G16X_STATUS_A_OFF;
    uint64_t work_rings_va = st->bundle_va + AGXW_G16X_BUNDLE_WORK_RINGS;

    /* Common prefix (g17/fw/initdata.rs::MainConfig + v26b123::MainConfig::init_merged). */
    put64_le(dst, 0x00u, st->hardware_va);
    put64_le(dst, 0x08u, st->firmware_area_va);
    put64_le(dst, 0x10u, st->firmware_area_va);
    put64_le(dst, 0x18u, 0u);

    for (uint32_t ch = 0u; ch < WORK_CHANNELS; ch++) {
        uint64_t s_va = grid_va + work_state_offset(ch);
        uint64_t r_va = work_rings_va + (work_ring_offset(ch) - AGXW_G16X_BUNDLE_WORK_RINGS);
        write_channel_entry(dst + 0x20u + (size_t)ch * 0x20u, s_va + 0x00u, s_va + 0x10u,
                            s_va + 0x20u, r_va);
    }
    {
        uint64_t cs_va = grid_va + CONTROL_STATE_OFF;
        uint64_t cr_va = main_va + AGXW_G16X_MAIN_CONTROL_RING;
        write_channel_entry(dst + 0x20u + CONTROL_CHANNEL * 0x20u, cs_va + 0x00u, cs_va + 0x10u,
                            cs_va + 0x20u, cr_va);
    }
    write_channel_entry(dst + 0x20u + EVENT_CHANNEL * 0x20u, status_a_va + STATUS_EVENT_STATE,
                        status_a_va + STATUS_EVENT_RING, status_a_va + STATUS_LOG_STATE,
                        status_a_va + STATUS_LOG_RING);
    write_channel_entry(dst + 0x20u + TRACE_CHANNEL * 0x20u, status_a_va + STATUS_TRACE_STATE,
                        status_a_va + STATUS_TRACE_RING, status_a_va + STATUS_STATS_STATE,
                        status_a_va + STATUS_STATS_RING);
    write_channel_entry(dst + 0x20u + CHANNEL_15 * 0x20u, status_a_va + STATUS_UNK_2D2C0, 0u, 0u,
                        0u);

    put32_le(dst, 0x250u, 0u); /* log_enable = 0 */
    for (uint32_t i = 0u; i < 5u; i++)
        put64_le(dst, 0x254u + (size_t)i * 8u, st->views_va[i]);
    put64_le(dst, 0x2d0u, st->zero_page_va);
    put64_le(dst, 0x2d8u, AGXW_G16X_PB_DESC_LOW_VA);
    put64_le(dst, 0x2e0u, AGXW_G16X_PB_DESC_VA);
    put64_le(dst, 0x2e8u, AGXW_G16X_PAGE_POOL_DESC_LOW_VA);
    put64_le(dst, 0x2f0u, AGXW_G16X_PAGE_POOL_DESC_VA);
    put32_le(dst, 0x300u, 4u);   /* merged secondary role word */
    put32_le(dst, 0x32cu, 0u);   /* merged clears primary unk_32c */
    put32_le(dst, 0x344u, 0u);   /* merged clears primary unk_344 */
    put32_le(dst, 0x3e0u, 0xffu);
    /* 26B123 MainConfig moves power_config_va to +0x481 (unaligned). */
    put64_le(dst, 0x481u, st->power_va);
}

static void init_hardware_data_26b123(uint8_t *dst, const struct agxw_g16x_boot_state *st,
                                      const struct g16x_reg_window *windows, uint32_t is_27_3)
{
    static const uint16_t unk_e0[24] = {
        0x2008u, 0u, 0u, 0u, 0u, 0x2008u, 0u, 0u, 0u, 0u, 0x2008u, 0u,
        0x24cbu, 0u, 0x2cfau, 0xc98au, 0x24cbu, 0xf4f6u, 0xe917u, 0x1877u, 0x24cbu, 0x38d9u, 0u,
        0xbdabu,
    };
    static const uint16_t unk_2d8[12] = {
        0x2000u, 0xfff8u, 0x2cdbu, 0xd32du, 0x2000u, 0xf500u,
        0xe926u, 0x21dau, 0x2000u, 0x38b6u, 8u,      0xc742u,
    };
    static const uint16_t unk_3e0[24] = {
        0x7fe0u, 0u, 0u, 0u, 0u, 0x7fe0u, 0u, 0u, 0u, 0u, 0x7fe0u, 0u,
        0x8000u, 0u, 0u, 0u, 0u, 0x8000u, 0u, 0u, 0u, 0u, 0x8000u, 0u,
    };
    static const uint16_t unk_5d8[12] = {
        0x2645u, 0x4b23u, 0xe98u,  0u,      0xea5fu, 0xd5a2u,
        0x3fffu, 0x4000u, 0x4000u, 0xca5eu, 0xf5a2u, 0x4000u,
    };
    static const uint32_t t6041_rel_a[11] = {
        0u,          0x41219d11u, 0x4194a46cu, 0x41cd5835u, 0x41f9b2d3u, 0x42220d2du,
        0x424ab13cu, 0x4279cf40u, 0x428cb17bu, 0x429da759u, 0x42c80000u,
    };
    static const uint32_t t6041_rel_b[11] = {
        0u,          0u,          0x41b4a529u, 0x4213bdf0u, 0x423d0842u, 0x42679ce6u,
        0x42882108u, 0x429d18c6u, 0x42a81085u, 0x42b694a5u, 0x42c80000u,
    };
    static const uint32_t default_freq_mhz[11] = {
        338u, 444u, 558u, 680u, 796u, 916u, 1038u, 1164u, 1296u, 1430u, 1578u,
    };
    static const uint32_t default_core_mv[11] = {
        560u, 590u, 620u, 650u, 680u, 710u, 750u, 790u, 830u, 880u, 940u,
    };
    static const uint32_t states_a[11] = {0u, 1u, 2u, 3u, 4u, 6u, 8u, 10u, 12u, 14u, 15u};
    static const uint32_t states_b[11] = {0u, 1u, 2u, 3u, 4u, 6u, 7u, 9u, 11u, 13u, 15u};

    /* Header [0..0x640] (g17/fw/initdata.rs::HwData). */
    put64_le(dst, 0x00u, UINT64_C(0x6f00000000));
    put64_le(dst, 0x08u, UINT64_C(0xffc00000));
    put64_le(dst, 0x10u, UINT64_C(0x1000000000));
    put64_le(dst, 0x18u, UINT64_C(0x1000000000));
    put64_le(dst, 0x20u, UINT64_C(0x2ffffff8000));
    put64_le(dst, 0x28u, UINT64_C(0xfffffc2181400000));
    for (size_t i = 0; i < 24u; i++) {
        put16_le(dst, 0xe0u + i * 2u, unk_e0[i]);
        put16_le(dst, 0x3e0u + i * 2u, unk_3e0[i]);
    }
    for (size_t i = 0; i < 12u; i++) {
        put16_le(dst, 0x2d8u + i * 2u, unk_2d8[i]);
        put16_le(dst, 0x5d8u + i * 2u, unk_5d8[i]);
    }

    /* 60-slot 26B123 RegisterTable at +0x640..+0xfa0 (v26b123.rs::RegisterTable). */
    for (size_t i = 0; i < sizeof(g16x_shared_slots_26b123); i++) {
        size_t off = 0x640u + (size_t)g16x_shared_slots_26b123[i] * 0x28u;
        put32_le(dst, off + 0x20u, 2u); /* RESERVED_SLOT_UNK_20 */
    }
    uint64_t gptbat_va = 0u;
    for (size_t i = 0; i < 25u; i++) {
        int new_slot = remap_reg_slot_26b123(windows[i].slot);
        if (new_slot < 0 || new_slot >= (int)REG_MAP_SLOTS_26B123)
            continue;
        uint64_t w_va = AGXW_G16X_MMIO_APERTURE + windows[i].va_offset;
        size_t off = 0x640u + (size_t)new_slot * 0x28u;
        put64_le(dst, off + 0x00u, windows[i].phys);
        put64_le(dst, off + 0x08u, w_va);
        put32_le(dst, off + 0x10u, windows[i].size * (uint32_t)windows[i].instances);
        put32_le(dst, off + 0x14u, windows[i].size);
        put64_le(dst, off + 0x18u, windows[i].unk_18);
        put32_le(dst, off + 0x20u, windows[i].unk_20);
        put32_le(dst, off + 0x24u, 0u);
        if (windows[i].phys == GPTBAT_PHYS)
            gptbat_va = w_va;
    }

    /* Separate GPTBAT pointer at +0xfa0 / +0xfa8 (v26b123.rs::HardwareData::init). */
    put64_le(dst, 0xfa0u, gptbat_va);
    put32_le(dst, 0xfa8u, GPTBAT_SIZE);

    /* Relocated chip header: legacy +0xe90..+0xebc -> +0xfb0..+0xfdc (+0x120 shift). */
    put32_le(dst, 0xfb0u, st->chip_id);
    put32_le(dst, 0xfb4u, 1u);
    put32_le(dst, 0xfb8u, 1u);
    put32_le(dst, 0xfc0u, 1u);
    put32_le(dst, 0xfc4u, 1u);
    put32_le(dst, 0xfd8u, 1u);

    /* Relocated body: legacy +0xec0..+0x2618 -> +0xfdc..+0x2734 (+0x11c shift). */
    put32_le(dst, 0xfe4u, 1u);     /* legacy +0xec8 */
    put32_le(dst, 0xfecu, 0x5dc0u); /* legacy +0xed0 */
    put32_le(dst, 0xff0u, 1u);
    put32_le(dst, 0xff4u, 0x10u);
    put32_le(dst, 0xffcu, 1u);
    put32_le(dst, 0x1000u, 1u);
    put32_le(dst, 0x1004u, 1u);
    put32_le(dst, 0x1020u, 0x1fu);
    put32_le(dst, 0x1040u, 4u);
    put32_le(dst, 0x1050u, 1u);
    put32_le(dst, 0x1054u, 1u);
    put32_le(dst, 0x1068u, 0x31u);
    put32_le(dst, 0x1088u, 1u);
    put32_le(dst, 0x10a4u, 6u);
    put32_le(dst, 0x10a8u, (st->chip_id == 0x6041u) ? 0xffu : 1u);
    put32_le(dst, 0x10c8u, 0u);
    put32_le(dst, 0x10d4u, (st->chip_id == 0x6040u) ? 19u : 20u);
    put32_le(dst, 0x10d8u, 4u);
    put32_le(dst, 0x10dcu, 6u);

    /* PerfGroup A at legacy +0xfc4 -> +0x10e0; PerfGroup B at legacy +0x1cd8 -> +0x1df4. */
    put32_le(dst, 0x10e0u, 10u);
    put32_le(dst, 0x1df4u, 10u);
    for (uint32_t i = 0u; i < 11u; i++) {
        uint32_t f = default_freq_mhz[i];
        uint32_t mv = default_core_mv[i];
        uint32_t sram = (mv < 810u) ? 810u : mv;
        put32_le(dst, 0x10e4u + (size_t)i * 4u, f);
        put32_le(dst, 0x1924u + (size_t)i * 4u, f); /* perf_b_freq_mhz (+0x1808 + 0x11c) */
        put32_le(dst, 0x1964u + (size_t)i * 4u, 0x3f828f5cu); /* 1.02f */
        put32_le(dst, 0x19e4u + (size_t)i * 4u, t6041_rel_a[i]);
        put32_le(dst, 0x1a24u + (size_t)i * 4u, t6041_rel_b[i]);
        put32_le(dst, 0x1ae4u + (size_t)i * 4u, states_a[i]);
        put32_le(dst, 0x1b24u + (size_t)i * 4u, states_b[i]);
        put32_le(dst, 0x1df8u + (size_t)i * 4u, f);
        for (uint32_t lane = 0u; lane < 16u; lane++) {
            put32_le(dst, 0x10e0u + 0x44u + ((size_t)i * 16u + lane) * 4u, mv);
            put32_le(dst, 0x10e0u + 0x444u + ((size_t)i * 16u + lane) * 4u, sram);
        }
        put32_le(dst, 0x1df4u + 0x44u + (size_t)i * 64u, mv);
        put32_le(dst, 0x1df4u + 0x444u + (size_t)i * 64u, sram);
    }

    /* Scheduler / work-channel table tail (+0x2544..+0x2610 shifted by +0x11c). */
    put32_le(dst, 0x2660u, 4u);
    put32_le(dst, 0x2664u, 6u);
    put32_le(dst, 0x2668u, 3u);
    put32_le(dst, 0x266cu, 7u);
    put32_le(dst, 0x2670u, 7u);
    put32_le(dst, 0x2684u, 5u);
    put32_le(dst, 0x268cu, 1u);
    put16_le(dst, 0x26aau, WORK_CHANNELS);
    put32_le(dst, 0x26b0u, (st->chip_id == 0x6041u) ? 0x2e0000u : 0u);
    put32_le(dst, 0x26b4u, 1u);
    put32_le(dst, 0x26b8u, 1u);
    put32_le(dst, 0x26bcu, 1u);
    put32_le(dst, 0x26c4u, 1u);
    put32_le(dst, 0x26c8u, 1u);
    put32_le(dst, 0x26ccu, 1u);
    for (uint32_t ch = 0u; ch < WORK_CHANNELS; ch++)
        put32_le(dst, 0x26d0u + (size_t)ch * 4u, UINT32_MAX);
    put32_le(dst, 0x2710u, 1u);
    put32_le(dst, 0x271cu, 150u); /* v26b123 native policy */
    /* macOS 27.3 (26C60/26C62) inserts a 4-byte forced-idle timeout u32 at +0x2720
     * (0 = disabled), shifting all subsequent HardwareData fields by +4 bytes. */
    uint32_t s273 = is_27_3 ? 4u : 0u;
    put32_le(dst, 0x2724u + s273, 1u);
    put32_le(dst, 0x272cu + s273, 0u);
    put32_le(dst, 0x2734u + s273, 1u);

    /* Completion ring descriptors at +0x2740/+0x2780 (26B123) or +0x2744/+0x2784 (26C62). */
    static const uint64_t comp_low[2] = {UINT64_C(0x7003f00000), UINT64_C(0x7003f28000)};
    static const uint32_t comp_off[2] = {0x2740u, 0x2780u};
    static const uint32_t comp_idx[2] = {0u, 2u};
    for (uint32_t i = 0u; i < 2u; i++) {
        uint32_t off = comp_off[i] + s273;
        put64_le(dst, off + 0x00u, comp_low[i]);
        put64_le(dst, off + 0x08u, st->completion_high_va[i]);
        put32_le(dst, off + 0x10u, 0x800u);
        put32_le(dst, off + 0x14u, 0x40u);
        put32_le(dst, off + 0x18u, comp_idx[i]);
    }

    /* QoS, Auxiliary, and 26B123/26C62 startup policy words (v26b123.rs:390-407). */
    put32_le(dst, 0x1044u, 12u);
    put64_le(dst, 0x27d8u + s273, st->qos_va);
    put64_le(dst, 0x27e0u + s273, st->auxiliary_va);
    put32_le(dst, 0x2844u + s273, 0x10000u);
    put32_le(dst, 0x2848u + s273, 0x10000u);
}

static void init_power_config_26b123(uint8_t *dst, const struct agxw_g16x_boot_state *st)
{
    uint64_t config_va = st->cluster_va + AGXW_G16X_SECONDARY_CFG_OFF;
    uint64_t status_va = config_va + 0x80u;

    /* Core 26B123 cold-start PowerConfig policy (v26b123.rs::PowerConfig::init). */
    put32_le(dst, 0x004u, 0x5dc00u);
    put32_le(dst, 0x008u, 0x5dc00u);
    put32_le(dst, 0x010u, 4u);
    put32_le(dst, 0x014u, 0x3f800000u);
    put32_le(dst, 0x02cu, 1u);
    put32_le(dst, 0x030u, 1u);
    put32_le(dst, 0x040u, 0x64u);
    put32_le(dst, 0x044u, 1u);
    put32_le(dst, 0x048u, 0x3e8u);
    put32_le(dst, 0x050u, 0x64u);
    put32_le(dst, 0x060u, 4u);
    put32_le(dst, 0x064u, 0x3f800000u);
    put32_le(dst, 0x06cu, 1u);
    put32_le(dst, 0x070u, 1u);
    put32_le(dst, 0x080u, 0x64u);
    put32_le(dst, 0x084u, 1u);
    put32_le(dst, 0x088u, 0x3e8u);
    put32_le(dst, 0x090u, 0x64u);
    put32_le(dst, 0x09cu, 1u);
    put32_le(dst, 0x0a0u, 1u);
    put32_le(dst, 0x0a4u, 1u);
    put32_le(dst, 0x0a8u, 1u);
    for (uint32_t i = 0u; i < 11u; i++)
        put32_le(dst, 0x0d0u + (size_t)i * 4u, 0x3f828f5cu);

    /* T6041 / T6040 26B123 cold-start policy words (v26b123.rs:157-179). */
    put32_le(dst, 0x0a80u, 8u);
    put32_le(dst, 0x0a8cu, 0x3f000000u);
    put32_le(dst, 0x0a94u, 0x3f000000u);
    put32_le(dst, 0x0ae0u, 0x5dc00u);
    put32_le(dst, 0x2204u, 0x42c80000u);
    put32_le(dst, 0x2220u, 100u);
    put32_le(dst, 0x29e4u, 124u);
    put32_le(dst, 0x29f0u, 0x3f77bdefu);
    put32_le(dst, 0x29f8u, 0x3d042108u);
    put32_le(dst, 0x2bbcu, 0x45fa0000u);
    put32_le(dst, 0x2c10u, 8000u);
    put32_le(dst, 0x2f0cu, 0x42c80000u);
    put32_le(dst, 0x2f34u, 1u);
    put32_le(dst, 0x6ac8u, 1u);

    /* Status and AON pointers + deterministic startup word. */
    put64_le(dst, 0x3b98u, status_va);
    put64_le(dst, 0x6340u, st->aon_va);
    put32_le(dst, 0x6a7cu, 0x47313658u); /* startup entropy word */

    /* Leakage coefficients for T6041 (hw/t6041.rs:501-513) in relocated tail +0x6ad4. */
    if (st->chip_id == 0x6041u) {
        put32_le(dst, 0x6ad4u + 0u * 4u, 0x44f9c000u);
        put32_le(dst, 0x6ad4u + 1u * 4u, 0x44f72000u);
        put32_le(dst, 0x6ad4u + 2u * 4u, 0x44f4b000u);
        put32_le(dst, 0x6ad4u + 3u * 4u, 0x44f15000u);
        put32_le(dst, 0x6ad4u + 32u * 4u, 0x43e40000u);
        put32_le(dst, 0x6ad4u + 33u * 4u, 0x43e40000u);
        put32_le(dst, 0x6ad4u + 34u * 4u, 0x43e40000u);
        put32_le(dst, 0x6ad4u + 35u * 4u, 0x43e40000u);
        put32_le(dst, 0x6ad4u + 52u * 4u, 0x44040000u);
        put32_le(dst, 0x6ad4u + 54u * 4u, 0x43df8000u);
    }
}

static void init_power_state_26b123(uint8_t *dst, const struct agxw_g16x_boot_state *st)
{
    static const struct {
        uint32_t off;
        uint32_t val;
    } base_words[] = {
        {0x010u, 31u},         {0x014u, 0x3cf5c290u}, {0x018u, 0x3f19999au}, {0x01cu, 40u},
        {0x020u, 1u},          {0x0c8u, 11000u},      {0x0ccu, 8000u},       {0x0d8u, 0x42080000u},
        {0x0dcu, 0x40baaaaau}, {0x0f0u, 9900u},       {0x0f4u, 200u},        {0x108u, 0x42c80000u},
        {0x10cu, 0x43c80000u}, {0x110u, 200u},        {0x128u, 1u},          {0x130u, 0x3e99999au},
        {0x134u, 0x3e0b4396u}, {0x624u, 0x41700000u}, {0x628u, 0x40a00000u}, {0x62cu, 32u},
        {0x630u, 1000u},       {0x640u, 900u},
    };
    for (size_t i = 0; i < sizeof(base_words) / sizeof(base_words[0]); i++)
        put32_le(dst, base_words[i].off, base_words[i].val);
    put32_le(dst, 0x12cu, st->max_power_mw);

    if (st->chip_id == 0x6040u) {
        /* hw/t6040.rs::CHIP_26B123.power_state_words */
        put32_le(dst, 0x014u, 0x3d25bea1u);
        put32_le(dst, 0x018u, 0x3f4f2e49u);
        put32_le(dst, 0x0d8u, 0x42140000u);
        put32_le(dst, 0x0dcu, 0x414eeeeeu);
        put32_le(dst, 0x130u, 0x3ecf2e49u);
        put32_le(dst, 0x134u, 0x3e3bd7b3u);
    }
}

static void init_region_c_26b123(uint8_t *dst, const struct agxw_g16x_boot_state *st,
                                 uint32_t idle_off_us)
{
    /* RegionCPrefix (v26b123.rs): prefix [0..0x38], +0x38 = 1, rest shifted +4. */
    put32_le(dst, 0x00u, 0u);     /* context_switch_timer_mask */
    put32_le(dst, 0x24u, 0xbb8u); /* 3000 */
    put32_le(dst, 0x30u, 1u);     /* idle_power_off */
    put32_le(dst, 0x34u, 1u);
    put32_le(dst, 0x38u, 1u); /* 26B123 inserted word */

    /* Legacy offsets >= 0x38 are shifted by +4. */
    put32_le(dst, 0x3cu + 4u, 0x78u);
    put16_le(dst, 0x54u + 4u, 0x0fa0u);
    put16_le(dst, 0x56u + 4u, 0x28u);
    put16_le(dst, 0x58u + 4u, 0xffffu);
    put32_le(dst, 0x5eu + 4u, 1u);
    put32_le(dst, 0x62u + 4u, 1u);
    put32_le(dst, 0x66u + 4u, 3u);
    dst[0x6au + 4u] = 1u;
    put32_le(dst, 0x78u + 4u, 1u);
    put32_le(dst, 0x84u + 4u, st->max_power_mw);
    put32_le(dst, 0x88u + 4u, 0x3e8u);
    put32_le(dst, 0x8cu + 4u, 0x3e8u);
    put32_le(dst, 0x98u + 4u, 0x3e8u);

    put32_le(dst, 0x7c4u + 4u, idle_off_us != 0u ? idle_off_us : 1500u);
    put32_le(dst, 0x7c8u + 4u, 0x3f800000u);
    put32_le(dst, 0x7ccu + 4u, 0x3f4ccccdu);
    put32_le(dst, 0x7d0u + 4u, 0x3e4ccccdu);
    put32_le(dst, 0x7d4u + 4u, 0x3f666666u);
    put32_le(dst, 0x7d8u + 4u, 0x3dcccccdU);
    put32_le(dst, 0x7dcu + 4u, 0x3e800000u);
    put32_le(dst, 0x7e0u + 4u, 0x3f19999au);
    put32_le(dst, 0x7e4u + 4u, 0x3f666666u);
    put32_le(dst, 0x7e8u + 4u, 6u);
    put32_le(dst, 0x7ecu + 4u, 1u);
    put32_le(dst, 0x7f0u + 4u, 1u);
    put32_le(dst, 0x7f4u + 4u, 0x64u);
    put32_le(dst, 0x7f8u + 4u, 0x64u);

    put32_le(dst, 0x998u + 4u, 0x28u);
    put32_le(dst, 0x99cu + 4u, 0xau);
    put32_le(dst, 0x9a0u + 4u, 0xfau);
    put32_le(dst, 0x9a4u + 4u, 1u);
    put32_le(dst, 0x9b8u + 4u, 2u);
    put32_le(dst, 0x9bcu + 4u, 40u);
    put32_le(dst, 0x9c0u + 4u, 5u);
    put32_le(dst, 0x9c8u + 4u, 0x28u);
    put32_le(dst, 0x9ccu + 4u, 50u);
    put32_le(dst, 0x9d0u + 4u, 1u);

    /* T6040/T6041 RegionC.unk_9e0 shifted +4 -> +0x9e4. */
    static const uint32_t unk_9e0[8] = {
        1u,           0x01020200u, 0x010a2801u, 0x28020101u,
        0x0101010au,  0x010a2802u, 0x28010101u, 0x0001010au,
    };
    for (size_t i = 0; i < 8u; i++)
        put32_le(dst, 0x9e4u + i * 4u, unk_9e0[i]);

    /* 26B123 cold-start policy words (v26b123.rs:92-93). */
    put32_le(dst, 0x9dcu, 50u);
    put32_le(dst, 0xe0cu, 250u);

    put32_le(dst, 0xe1du + 4u, 1u);
    put32_le(dst, 0xe39u + 4u, 3u);
    put32_le(dst, 0xe3du + 4u, 1u);
}

static void init_aon_table_26b123(uint8_t *dst, const struct agxw_g16x_boot_state *st)
{
    const struct g16x_aon_sensor *rows =
        (st->chip_id == 0x6040u) ? g16x_t6040_aon : g16x_t6041_aon;
    size_t count = (st->chip_id == 0x6040u) ? 3u : 5u;
    for (size_t i = 0; i < count; i++) {
        put32_le(dst, i * 12u + 0u, rows[i].key_be);
        put32_le(dst, i * 12u + 4u, rows[i].selector);
        put32_le(dst, i * 12u + 8u, rows[i].config);
    }
}

static void init_pb_and_index_tables(uint8_t *pb_cpu, uint8_t *idx_cpu)
{
    /* PbDescriptorTable::BOOT (g17/fw/initdata.rs:2271). */
    put32_le(pb_cpu, 0x00u, 0x19000u);
    put32_le(pb_cpu, 0x04u, 0x20u);
    put32_le(pb_cpu, 0x10u, 0x77000u);
    put32_le(pb_cpu, 0x14u, 0x80u);
    put32_le(pb_cpu, 0x18u, 0x17u);
    put32_le(pb_cpu, 0x1cu, 0x17u);

    /* IndexTable (g17/fw/initdata.rs:2377). */
    uint32_t out = 0u;
    for (uint32_t g = 0u; g < 6u; g++) {
        uint32_t base = 0x11u + g * 5u;
        for (uint32_t k = 0u; k < 4u; k++)
            put32_le(idx_cpu, (size_t)(out++) * 4u, base + k);
    }
    for (uint32_t g = 0u; g < 2u; g++) {
        uint32_t base = 0x3cu + g * 5u;
        for (uint32_t k = 0u; k < 4u; k++)
            put32_le(idx_cpu, (size_t)(out++) * 4u, base + k);
    }
}

/* ---------------- Device Control Ring & Event Draining ---------------- */

static int send_devctl(struct agxw_g17_boot *b, const uint8_t record[DEVCTL_RECORD_SIZE],
                       int asserts_power)
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(b);
    if (st == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;

    uint32_t prod = st->control_producer;
    uint32_t next = (prod + 1u) % DEVCTL_SLOTS;
    uint32_t cons = ld32_a(buf_u8(&st->cluster), CONTROL_STATE_OFF + 0x00u);
    if (next == cons)
        return AGXW_G17_BOOT_ERR_BUSY;

    size_t ring_off = AGXW_G16X_BUNDLE_MAIN_CONFIG + AGXW_G16X_MAIN_CONTROL_RING +
                      (size_t)prod * DEVCTL_RECORD_SIZE;
    memcpy(buf_u8(&st->bundle) + ring_off, record, DEVCTL_RECORD_SIZE);
    clean_poc(b, buf_u8(&st->bundle) + ring_off, DEVCTL_RECORD_SIZE);

    if (asserts_power) {
        st->power_assert_tally++;
        put32_le(buf_u8(&st->region_c), AGXW_G16X_REGION_C_POWER_TALLY_OFF, st->power_assert_tally);
        clean_poc(b, buf_u8(&st->region_c) + (AGXW_G16X_REGION_C_POWER_TALLY_OFF & ~63u), 128u);
    }

    barrier(b);
    st32_a(buf_u8(&st->cluster), CONTROL_STATE_OFF + 0x20u, next);
    clean_poc(b, buf_u8(&st->cluster) + CONTROL_STATE_OFF, 0x40u);
    st->control_producer = next;
    barrier(b);

    return mbox_send(b, EP_DOORBELL, MSG_CONTROL_NOTIFY);
}

static void drain_event_ring(struct agxw_g17_boot *b)
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(b);
    if (st == NULL || st->cluster.cpu == NULL)
        return;

    uint8_t *status_a = buf_u8(&st->cluster) + AGXW_G16X_STATUS_A_OFF;
    uint32_t prod = ld32_a(status_a, STATUS_EVENT_STATE + 0x20u);
    uint32_t cons = st->event_consumer;

    for (uint32_t i = 0u; i < REPORT_DRAIN_BUDGET && cons != prod && cons < EVENT_SLOTS; i++) {
        size_t off = STATUS_EVENT_RING + (size_t)cons * EVENT_RECORD_SIZE;
        uint32_t tag = ld32_a(status_a, off);

        if (tag == EVENT_TAG_STAMP) {
            uint64_t m0 = 0u, m1 = 0u;
            memcpy(&m0, status_a + off + 4u, 8u);
            memcpy(&m1, status_a + off + 12u, 8u);
            b->signalled[0] |= m0;
            b->signalled[1] |= m1;
        } else if (tag == EVENT_TAG_RESTART) {
            st->recovery_events++;
            b->trace.recovery_events++;
        } else if (tag == EVENT_TAG_TVB_GROW) {
            if (st->tvb_count < AGXW_G16X_TVB_GROW_QUEUE) {
                struct agxw_g16x_tvb_grow_request *q = &st->tvb_queue[st->tvb_count++];
                q->vm_slot = (int32_t)ld32_a(status_a, off + 0x04u);
                q->buffer_slot = ld32_a(status_a, off + 0x08u);
                q->counter = ld32_a(status_a, off + 0x0cu);
                q->subpipe = ld32_a(status_a, off + 0x10u);
                memcpy(&q->halt_count, status_a + off + 0x14u, 8u);
            }
        } else if (tag == EVENT_TAG_CHANNEL_ERROR) {
            st->channel_errors++;
            uint32_t engine = ld32_a(status_a, off + 0x08u);
            uint32_t stamp = ld32_a(status_a, off + 0x10u);
            uint8_t ack[DEVCTL_RECORD_SIZE];
            memset(ack, 0, sizeof(ack));
            put32_le(ack, 0x00u, DEVCTL_OP_CHANNEL_ERROR_ACK);
            put32_le(ack, 0x04u, engine);
            put64_le(ack, 0x10u, (uint64_t)stamp);
            (void)send_devctl(b, ack, 1);
        }

        st->event_records++;
        cons = (cons + 1u) % EVENT_SLOTS;
    }

    if (cons != st->event_consumer) {
        st->event_consumer = cons;
        st32_a(status_a, STATUS_EVENT_STATE + 0x00u, cons);
        clean_poc(b, status_a + STATUS_EVENT_STATE, 0x40u);
        barrier(b);
    }

    /* Drain stats ring (PSTATE_8MS telemetry). */
    uint32_t s_prod = ld32_a(status_a, STATUS_STATS_STATE + 0x20u);
    uint32_t s_cons = st->stats_consumer;
    for (uint32_t i = 0u; i < REPORT_DRAIN_BUDGET && s_cons != s_prod && s_cons < STATS_SLOTS;
         i++) {
        size_t off = STATUS_STATS_RING + (size_t)s_cons * EVENT_RECORD_SIZE;
        uint32_t stag = ld32_a(status_a, off);
        if (stag == 0x19u || stag == 0x1bu) {
            st->stats_pstate = ld32_a(status_a, off + 0x04u);
            st->stats_power_mw = ld32_a(status_a, off + 0x08u);
            st->stats_samples++;
        }
        s_cons = (s_cons + 1u) % STATS_SLOTS;
    }
    if (s_cons != st->stats_consumer) {
        st->stats_consumer = s_cons;
        st32_a(status_a, STATUS_STATS_STATE + 0x00u, s_cons);
        clean_poc(b, status_a + STATUS_STATS_STATE, 0x40u);
        barrier(b);
    }

    /* Drain trace ring so it never backs up. */
    uint32_t t_prod = ld32_a(status_a, STATUS_TRACE_STATE + 0x20u);
    if (t_prod < TRACE_SLOTS && t_prod != st->trace_consumer) {
        st->trace_consumer = t_prod;
        st32_a(status_a, STATUS_TRACE_STATE + 0x00u, t_prod);
        clean_poc(b, status_a + STATUS_TRACE_STATE, 0x40u);
        barrier(b);
    }
}

/* ---------------- Main Boot Sequence ---------------- */

int agxw_g16x_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                       const struct agxw_g17_boot_config *config)
{
    if (b == NULL || ops == NULL || config == NULL || !ops->read32 || !ops->write32 ||
        !ops->read64 || !ops->write64 || !config->graph_ops.allocate ||
        !config->uat_ops.allocate_page || !config->uat_ops.resolve_page)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    if (config->regions[AGXW_G17_REGION_HANDOFF].cpu == NULL ||
        config->regions[AGXW_G17_REGION_TTBS].cpu == NULL ||
        config->regions[AGXW_G17_REGION_PAGETABLES].cpu == NULL ||
        config->lower_root.cpu_cookie == 0u)
        return AGXW_G17_BOOT_ERR_REGION;

    {
        struct agxw_g17_boot_ops saved_ops = *ops;
        struct agxw_g17_boot_config saved_cfg = *config;
        memset(b, 0, sizeof(*b));
        b->attempted = 1u;
        b->ops = saved_ops;
        b->config = saved_cfg;
    }
    b->ticks_per_us = (b->config.counter_hz >= 1000000u)
                          ? (uint32_t)(b->config.counter_hz / 1000000u)
                          : 24u;
    if (b->ticks_per_us == 0u || b->ticks_per_us > AGXW_G17_COUNTER_MAX_TICKS_PER_US)
        b->ticks_per_us = 24u;

    b->trace.magic = AGXW_G17_TRACE_MAGIC;
    b->trace.version = AGXW_G17_TRACE_VERSION;
    b->trace.size = sizeof(b->trace);
    b->trace.stage = AGXW_G17_STAGE_ADMIT;

    /* Allocate heap-resident boot state. */
    struct agxw_g17_buffer self_buf;
    memset(&self_buf, 0, sizeof(self_buf));
    uint32_t self_pages =
        (uint32_t)((sizeof(struct agxw_g16x_boot_state) + PAGE_BYTES - 1u) / PAGE_BYTES);
    if (b->config.graph_ops.allocate(b->config.graph_ops.context, 0x6040u, self_pages, &self_buf) !=
            0 ||
        self_buf.cpu == NULL)
        return fail(b, AGXW_G17_BOOT_ERR_GRAPH, 0x6040u);
    memset(self_buf.cpu, 0, (size_t)self_pages * (size_t)PAGE_BYTES);
    struct agxw_g16x_boot_state *st = (struct agxw_g16x_boot_state *)self_buf.cpu;
    st->self_buf = self_buf;
    st->dynamic_next = AGXW_G16X_DYNAMIC_HIGH_START;
    b->g16x = st;

    /* Step 1: Power on GPX -> GFX. */
    b->trace.stage = AGXW_G17_STAGE_POWER;
    int rc = power_domain_set(b, SGX_PMGR_GPX, PMGR_PS_ACTIVE);
    if (rc != 0)
        return rc;
    rc = power_domain_set(b, SGX_PMGR_GFX, PMGR_PS_ACTIVE);
    if (rc != 0)
        return rc;
    if (b->ops.on_power_state)
        b->ops.on_power_state(b->ops.context, 1u);

    /* Step 2: Identity check (T6040 = 0x0a03xxxx, T6041 = 0x0a04xxxx; refuse T6032/others). */
    b->trace.stage = AGXW_G17_STAGE_IDENTITY;
    uint32_t id_ver = rd32(b, AGXW_G17_WINDOW_SGX, SGX_ID_VERSION);
    uint32_t id_c1 = rd32(b, AGXW_G17_WINDOW_SGX, SGX_ID_COUNTS_1);
    uint32_t mask0 = rd32(b, AGXW_G17_WINDOW_SGX, SGX_CORE_MASK_0);
    uint32_t mask1 = rd32(b, AGXW_G17_WINDOW_SGX, SGX_CORE_MASK_1);
    uint32_t mask2 = rd32(b, AGXW_G17_WINDOW_SGX, SGX_CORE_MASK_2);
    b->trace.id_version = id_ver;
    b->trace.id_counts_1 = id_c1;
    b->trace.core_masks[0] = mask0;
    b->trace.core_masks[1] = mask1;
    b->trace.core_masks[2] = mask2;

    uint32_t family = (id_ver >> 24) & 0xffu;
    uint32_t variant = (id_ver >> 16) & 0xffu;
    if (family != 0x0au || (variant != 3u && variant != 4u))
        return fail(b, AGXW_G17_BOOT_ERR_IDENTITY, id_ver);

    uint32_t detected_chip = (variant == 3u) ? 0x6040u : 0x6041u;
    if (config->chip_id != 0u && config->chip_id != detected_chip)
        return fail(b, AGXW_G17_BOOT_ERR_IDENTITY,
                    ((uint64_t)config->chip_id << 32) | id_ver);

    st->chip_id = detected_chip;
    st->num_clusters = (detected_chip == 0x6040u) ? 2u : 4u;
    uint32_t mask_pop = 0u;
    for (uint32_t bit = 0u; bit < 32u; bit++) {
        if ((mask0 & (1u << bit)) != 0u)
            mask_pop++;
        if ((mask1 & (1u << bit)) != 0u)
            mask_pop++;
    }
    if (detected_chip == 0x6040u) {
        st->active_cores = (mask_pop == 16u || mask_pop == 20u) ? mask_pop : 20u;
        st->ta_mode_1 = 0u;
        st->max_power_mw = 60000u;
    } else {
        st->active_cores = (mask_pop == 32u) ? 32u : 40u;
        st->ta_mode_1 = (st->active_cores >= 40u) ? 1u : 0u;
        st->max_power_mw = 129702u;
    }
    b->trace.total_cores = st->active_cores;

    /* Step 3: UAT preparation (42/42 IAS/OAS, handoff_lock = false, clean_tables = true). */
    b->trace.stage = AGXW_G17_STAGE_UAT_PREPARE;
    struct agxw_g17_memory_region *handoff = &b->config.regions[AGXW_G17_REGION_HANDOFF];
    struct agxw_g17_memory_region *ttbs = &b->config.regions[AGXW_G17_REGION_TTBS];
    struct agxw_g17_memory_region *pt = &b->config.regions[AGXW_G17_REGION_PAGETABLES];
    uint8_t *lower_root_cpu = (uint8_t *)(uintptr_t)b->config.lower_root.cpu_cookie;

    memset(handoff->cpu, 0, (size_t)AGXW_G17_HANDOFF_MIN);
    st32_a(handoff->cpu, HANDOFF_SLOT_OFF, UINT32_MAX); /* handoff_slot = 0xffffffff */
    st64_a(handoff->cpu, HANDOFF_MAGIC_AP_OFF, HANDOFF_MAGIC_AP);
    clean_poc(b, handoff->cpu, (size_t)AGXW_G17_HANDOFF_MIN);

    memset(ttbs->cpu, 0, TTBAT_SLOTS * 16u);
    memset(lower_root_cpu, 0, (size_t)PAGE_BYTES);
    clean_poc(b, lower_root_cpu, (size_t)PAGE_BYTES);

    struct agxw_kernel_uat_page upper_root;
    upper_root.physical_address = pt->physical;
    upper_root.cpu_cookie = (uint64_t)(uintptr_t)pt->cpu;
    upper_root.platform_cookie = pt->physical;
    struct ntasi_agx_uat_params uat_geom = {42u, 42u};
    agxw_kernel_uat_init(&b->mapper, &b->config.uat_ops);
    rc = agxw_kernel_uat_configure_geometry(&b->mapper, &b->config.lower_root, &upper_root,
                                            0u, UINT64_MAX - (PAGE_BYTES - 1u), &uat_geom);
    if (rc != 0)
        return fail(b, AGXW_G17_BOOT_ERR_UAT, (uint64_t)(uint32_t)rc);

    st64_a(ttbs->cpu, 0u, b->config.lower_root.physical_address | TTB_VALID);
    st64_a(ttbs->cpu, 8u, pt->physical | TTB_VALID);
    b->trace.lower_root = b->config.lower_root.physical_address;
    b->trace.upper_root = pt->physical;
    clean_poc(b, ttbs->cpu, TTBAT_SLOTS * 16u);
    barrier(b);
    if (b->ops.tlbi_all)
        b->ops.tlbi_all(b->ops.context);

    /* Step 4: Start single ASC (Role 0) & complete RTKit bringup. */
    b->trace.stage = AGXW_G17_STAGE_CPU_START_GFX;
    uint32_t ctrl = rd32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL);
    wr32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL, ctrl | ASC_CPU_RUN);
    b->roles[0].cpu_started = 1u;
    b->trace.cpu_started_mask |= 1u;

    b->trace.stage = AGXW_G17_STAGE_RTKIT_GFX;
    {
        uint64_t start = ticks(b);
        uint64_t limit = (uint64_t)RTKIT_WAIT_US * ticks_per_us(b);
        for (uint32_t i = 0; i < 50000u; i++) {
            rc = mbox_service(b);
            if (rc != 0)
                return rc;
            if (b->roles[0].iop_ack && b->roles[0].ap_ack)
                break;
            if (b->ops.counter && (ticks(b) - start) >= limit)
                break;
            sleep_us(b, RTKIT_STEP_US);
        }
        if (!b->roles[0].iop_ack || !b->roles[0].ap_ack)
            return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT,
                        ((uint64_t)b->roles[0].iop_ack << 8) | b->roles[0].ap_ack);
    }

    /* Step 5: Map 25 physical MMIO register windows & build 26B123 merged-root graph. */
    b->trace.stage = AGXW_G17_STAGE_GRAPH_BUILD;
    const struct g16x_reg_window *windows =
        (st->chip_id == 0x6040u) ? g16x_t6040_windows : g16x_t6041_windows;
    for (size_t i = 0; i < 25u; i++) {
        for (uint32_t inst = 0u; inst < windows[i].instances; inst++) {
            uint64_t phys = windows[i].phys + (uint64_t)inst * windows[i].phys_stride;
            uint64_t va = AGXW_G16X_MMIO_APERTURE + windows[i].va_offset +
                          (uint64_t)inst * windows[i].size;
            uint64_t page_mask = PAGE_BYTES - 1u;
            uint64_t start_va = va & ~page_mask;
            uint64_t start_pa = phys & ~page_mask;
            uint32_t span_pages = (uint32_t)(((va + windows[i].size - start_va) + page_mask) / PAGE_BYTES);
            rc = map_contiguous_pages(b, start_va, start_pa, span_pages, G16X_MEM_FW_MMIO);
            if (rc != 0)
                return rc;
        }
    }

    /* Allocate fixed + dynamic 26B123 kernel objects. */
    if ((rc = alloc_and_map_obj(b, 1u, PAGE_BYTES, AGXW_G16X_PB_DESC_VA, G16X_MEM_FW_PRIV_RW,
                                &st->pb_desc)) != 0 ||
        (rc = alloc_and_map_obj(b, 2u, PAGE_BYTES, AGXW_G16X_PAGE_POOL_DESC_VA,
                                G16X_MEM_FW_PRIV_RW, &st->page_pool_desc)) != 0 ||
        (rc = map_buffer_pages(b, AGXW_G16X_PB_DESC_LOW_VA, &st->pb_desc,
                               G16X_MEM_GPU_SHARED_RW)) != 0 ||
        (rc = map_buffer_pages(b, AGXW_G16X_PAGE_POOL_DESC_LOW_VA, &st->page_pool_desc,
                               G16X_MEM_GPU_SHARED_RW)) != 0 ||
        (rc = alloc_dynamic_obj(b, 3u, 0xc000u, G16X_MEM_FW_PRIV_RW, &st->roots,
                                &st->roots_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 4u, AGXW_G16X_CLUSTER_SIZE, G16X_MEM_FW_SHARED_RW,
                                &st->cluster, &st->cluster_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 5u, AGXW_G16X_BUNDLE_SIZE, G16X_MEM_FW_SHARED_RW,
                                &st->bundle, &st->bundle_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 6u, PAGE_BYTES, G16X_MEM_FW_PRIV_RW, &st->hardware,
                                &st->hardware_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 7u, 0x8000u, G16X_MEM_FW_PRIV_RW, &st->power,
                                &st->power_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 8u, PAGE_BYTES, G16X_MEM_FW_SHARED_RW, &st->region_a,
                                &st->region_a_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 9u, PAGE_BYTES, G16X_MEM_FW_SHARED_RW, &st->region_c,
                                &st->region_c_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 10u, PAGE_BYTES, G16X_MEM_FW_SHARED_RW, &st->power_state,
                                &st->power_state_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 11u, PAGE_BYTES, G16X_MEM_FW_PRIV_RW, &st->aon,
                                &st->aon_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 12u, PAGE_BYTES, G16X_MEM_FW_PRIV_RW, &st->auxiliary,
                                &st->auxiliary_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 13u, PAGE_BYTES, G16X_MEM_FW_SHARED_RW, &st->qos,
                                &st->qos_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 14u, PAGE_BYTES, G16X_MEM_FW_SHARED_RW, &st->fwctl,
                                &st->fwctl_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 15u, PAGE_BYTES, G16X_MEM_FW_PRIV_RW, &st->zero_page,
                                &st->zero_page_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 16u, 0x10000u, G16X_MEM_FW_PRIV_RW, &st->index_table,
                                &st->index_table_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 17u, 0x20000u, G16X_MEM_FW_SHARED_RW,
                                &st->completion_rings[0], &st->completion_high_va[0])) != 0 ||
        (rc = alloc_dynamic_obj(b, 18u, 0x20000u, G16X_MEM_FW_SHARED_RW,
                                &st->completion_rings[1], &st->completion_high_va[1])) != 0 ||
        (rc = alloc_dynamic_obj(b, 19u, PAGE_BYTES, G16X_MEM_FW_PRIV_RW, &st->firmware_area,
                                &st->firmware_area_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 20u, AGXW_G16X_PM_METRICS_SIZE, G16X_MEM_FW_SHARED_RW,
                                &st->pm_metrics, &st->pm_metrics_fw_va)) != 0 ||
        (rc = alloc_dynamic_obj(b, 21u, PAGE_BYTES, G16X_MEM_FW_SHARED_RW, &st->stamps[0],
                                &st->stamps_va[0])) != 0 ||
        (rc = alloc_dynamic_obj(b, 22u, PAGE_BYTES, G16X_MEM_FW_SHARED_RW, &st->stamps[1],
                                &st->stamps_va[1])) != 0)
        return rc;

    for (uint32_t i = 0u; i < 5u; i++) {
        rc = alloc_dynamic_obj(b, 30u + i, PAGE_BYTES, G16X_MEM_FW_PRIV_RW, &st->views[i],
                               &st->views_va[i]);
        if (rc != 0)
            return rc;
    }

    /* Map context-0 low aliases for completion rings and PM metrics. */
    if ((rc = map_buffer_pages(b, UINT64_C(0x7003f00000), &st->completion_rings[0],
                               G16X_MEM_GPU_SHARED_RW)) != 0 ||
        (rc = map_buffer_pages(b, UINT64_C(0x7003f28000), &st->completion_rings[1],
                               G16X_MEM_GPU_SHARED_RW)) != 0 ||
        (rc = map_buffer_pages(b, AGXW_G16X_PM_METRICS_LOW_VA, &st->pm_metrics,
                               G16X_MEM_GPU_SHARED_RW)) != 0)
        return rc;

    /* Detect macOS 27.3 (26C60/26C62, RTKit-3514.60.x) from firmware text or KM probe. */
    uint32_t is_27_3 = b->config.fw_v27_3;
    if (!is_27_3 && b->config.g15c_text.cpu != NULL && b->config.g15c_text.size >= 0x240u) {
        is_27_3 = agxw_g17_fw_text_is_v27_3(b->config.g15c_text.cpu, b->config.g15c_text.size);
    }

    /* Populate every 26B123/26C62 InitData object. */
    init_pb_and_index_tables(buf_u8(&st->pb_desc), buf_u8(&st->index_table));
    init_aon_table_26b123(buf_u8(&st->aon), st);
    init_hardware_data_26b123(buf_u8(&st->hardware), st, windows, is_27_3);
    init_power_config_26b123(buf_u8(&st->power), st);
    init_power_state_26b123(buf_u8(&st->power_state), st);
    init_region_c_26b123(buf_u8(&st->region_c), st, b->config.idle_off_us);

    /* Status A, Status B, and SecondaryConfig inside cluster. */
    put32_le(buf_u8(&st->cluster), AGXW_G16X_STATUS_A_OFF + 0x04u, 1u);
    put32_le(buf_u8(&st->cluster), AGXW_G16X_STATUS_B_OFF + 0x04u, 1u);
    put64_le(buf_u8(&st->cluster), AGXW_G16X_STATUS_B_OFF + AGXW_G16X_STATB_FWCTL_STATE,
             st->fwctl_va);
    put64_le(buf_u8(&st->cluster), AGXW_G16X_STATUS_B_OFF + AGXW_G16X_STATB_FWCTL_RING,
             st->fwctl_va + 0x40u);
    put32_le(buf_u8(&st->cluster), AGXW_G16X_SECONDARY_CFG_OFF + 0x14u, 1u);
    put32_le(buf_u8(&st->cluster), AGXW_G16X_SECONDARY_CFG_OFF + 0x2cu, 1u);
    put32_le(buf_u8(&st->cluster), AGXW_G16X_SECONDARY_CFG_OFF + 0x30u, 1u);
    put32_le(buf_u8(&st->cluster), AGXW_G16X_SECONDARY_CFG_OFF + 0x40u, 1u);
    put32_le(buf_u8(&st->cluster), AGXW_G16X_SECONDARY_CFG_OFF + 0x4cu, 1u);
    put32_le(buf_u8(&st->cluster), AGXW_G16X_SECONDARY_CFG_OFF + 0x50u, 0x186au);

    /* 26B123/26C62 merged MainConfig & merged Root. */
    init_main_config_26b123(buf_u8(&st->bundle) + AGXW_G16X_BUNDLE_MAIN_CONFIG, st);
    init_merged_root_26b123(buf_u8(&st->roots), st->region_a_va, st->region_c_va,
                            st->bundle_va + AGXW_G16X_BUNDLE_MAIN_CONFIG,
                            st->cluster_va + AGXW_G16X_STATUS_A_OFF,
                            st->cluster_va + AGXW_G16X_STATUS_B_OFF, st->power_state_va,
                            st->cluster_va + AGXW_G16X_SECONDARY_CFG_OFF, is_27_3);

    /* Clean every host-built object to PoC (clean_tables = true). */
    clean_poc(b, st->roots.cpu, buf_bytes(&st->roots));
    clean_poc(b, st->cluster.cpu, buf_bytes(&st->cluster));
    clean_poc(b, st->bundle.cpu, buf_bytes(&st->bundle));
    clean_poc(b, st->hardware.cpu, buf_bytes(&st->hardware));
    clean_poc(b, st->power.cpu, buf_bytes(&st->power));
    clean_poc(b, st->region_a.cpu, buf_bytes(&st->region_a));
    clean_poc(b, st->region_c.cpu, buf_bytes(&st->region_c));
    clean_poc(b, st->power_state.cpu, buf_bytes(&st->power_state));
    clean_poc(b, st->aon.cpu, buf_bytes(&st->aon));
    clean_poc(b, st->pb_desc.cpu, buf_bytes(&st->pb_desc));
    clean_poc(b, st->page_pool_desc.cpu, buf_bytes(&st->page_pool_desc));
    clean_poc(b, st->index_table.cpu, buf_bytes(&st->index_table));
    clean_poc(b, pt->cpu, (size_t)PAGE_BYTES);
    clean_poc(b, lower_root_cpu, (size_t)PAGE_BYTES);
    barrier(b);
    if (b->ops.tlbi_all)
        b->ops.tlbi_all(b->ops.context);

    /* Step 6: Publish merged root (InitAck::Status -> poll status_a + 0x14 == 1). */
    b->trace.stage = AGXW_G17_STAGE_INITDATA_GFX;
    b->trace.initdata_root[0] = st->roots_va;
    int valid = 0;
    uint64_t db = agxw_g17_initdata_doorbell(st->roots_va, &valid);
    if (!valid)
        return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, st->roots_va);
    /* Start application endpoints 0x20 and 0x21. */
    if ((rc = mbox_send(b, EP_MGMT, ((uint64_t)5u << 52) | ((uint64_t)EP_FIRMWARE << 32) | 2u)) !=
            0 ||
        (rc = mbox_send(b, EP_MGMT, ((uint64_t)5u << 52) | ((uint64_t)EP_DOORBELL << 32) | 2u)) !=
            0 ||
        (rc = mbox_send(b, EP_FIRMWARE, db)) != 0)
        return rc;

    {
        uint64_t start = ticks(b);
        uint64_t limit = (uint64_t)INIT_STATUS_WAIT_US * ticks_per_us(b);
        uint32_t ack_word = 0u;
        for (uint32_t i = 0; i < 5000u; i++) {
            rc = mbox_service(b);
            if (rc != 0)
                return rc;
            ack_word = ld32_a(buf_u8(&st->cluster), AGXW_G16X_STATUS_A_OFF + 0x14u);
            if (ack_word == 1u || b->roles[0].acked != 0u)
                break;
            if (b->ops.counter && (ticks(b) - start) >= limit)
                break;
            sleep_us(b, INIT_STATUS_STEP_US);
        }
        if (ack_word != 1u && b->roles[0].acked == 0u)
            return fail(b, AGXW_G17_BOOT_ERR_TIMEOUT, ack_word);
        b->roles[0].acked = 1u;
        b->trace.role[0].initdata_acked = 1u;
    }

    b->running = 1u;
    b->trace.stage = AGXW_G17_STAGE_RUNNING;
    return AGXW_G17_BOOT_OK;
}

/* ---------------- Runtime Boot Services ---------------- */

int agxw_g16x_boot_poll(struct agxw_g17_boot *b)
{
    if (b == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    int rc = mbox_service(b);
    if (rc != 0)
        return rc;
    drain_event_ring(b);
    return 0;
}

int agxw_g16x_boot_reports_pending(struct agxw_g17_boot *b)
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(b);
    if (st == NULL || !b->running || b->faulted)
        return 0;
    const uint8_t *status_a = buf_u8(&st->cluster) + AGXW_G16X_STATUS_A_OFF;
    uint32_t ev_prod = ld32_a(status_a, STATUS_EVENT_STATE + 0x20u);
    uint32_t st_prod = ld32_a(status_a, STATUS_STATS_STATE + 0x20u);
    return (ev_prod != st->event_consumer) || (st_prod != st->stats_consumer);
}

int agxw_g16x_boot_reports_need_wake(struct agxw_g17_boot *b)
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(b);
    if (st == NULL || !b->running || b->faulted)
        return 0;
    const uint8_t *status_a = buf_u8(&st->cluster) + AGXW_G16X_STATUS_A_OFF;
    return ld32_a(status_a, STATUS_EVENT_STATE + 0x20u) != st->event_consumer;
}

int agxw_g16x_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload)
{
    if (b == NULL || role != 0u || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    return mbox_send(b, EP_DOORBELL, payload);
}

static int write_ttbat_slot(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0, uint64_t ttb1,
                            int require_empty, int allow_faulted)
{
    if (b == NULL || ctx < 5u || ctx >= 63u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (!allow_faulted && (!b->running || b->faulted))
        return AGXW_G17_BOOT_ERR_STATE;
    if (b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;

    uint8_t *ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    size_t off = (size_t)ctx * 16u;
    if (require_empty && (ld64_a(ttbs, off) != 0u || ld64_a(ttbs, off + 8u) != 0u))
        return AGXW_G17_BOOT_ERR_BUSY;

    st64_a(ttbs, off, ttb0);
    st64_a(ttbs, off + 8u, ttb1);
    clean_poc(b, ttbs + off, 16u);
    barrier(b);
    if (b->ops.tlbi_asid)
        b->ops.tlbi_asid(b->ops.context, ctx);
    else if (b->ops.tlbi_all)
        b->ops.tlbi_all(b->ops.context);
    return 0;
}

int agxw_g16x_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1)
{
    return write_ttbat_slot(b, ctx, ttb0, ttb1, 1, 0);
}

int agxw_g16x_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1)
{
    return write_ttbat_slot(b, ctx, ttb0, ttb1, 0, 0);
}

int agxw_g16x_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                    uint64_t ttb1)
{
    return write_ttbat_slot(b, ctx, ttb0, ttb1, 0, 1);
}

void agxw_g16x_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    if (b != NULL)
        (void)fail(b, status, detail);
}

static int stop_confirm(struct agxw_g17_boot *b, uint32_t *ctrl_out, uint32_t *stat_out)
{
    stop_cpu_request(b);
    uint64_t start = ticks(b);
    uint64_t limit = (uint64_t)STOP_WAIT_US * ticks_per_us(b);
    uint32_t ctrl = 0u, stat = 0u;
    for (uint32_t i = 0; i < 2500u; i++) {
        ctrl = rd32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL);
        stat = rd32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_STATUS);
        if ((ctrl & ASC_CPU_RUN) == 0u)
            break;
        if (b->ops.counter && (ticks(b) - start) >= limit)
            break;
        sleep_us(b, STOP_STEP_US);
    }
    if (ctrl_out)
        *ctrl_out = ctrl;
    if (stat_out)
        *stat_out = stat;
    return (ctrl & ASC_CPU_RUN) == 0u ? 0 : AGXW_G17_BOOT_ERR_TIMEOUT;
}

int agxw_g16x_boot_stop_retained(struct agxw_g17_boot *b)
{
    if (b == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    b->running = 0u;
    int rc = stop_confirm(b, NULL, NULL);
    b->trace.retained = 1u;
    return rc;
}

int agxw_g16x_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out)
{
    if (b == NULL || out == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    b->running = 0u;

    uint32_t ctrl = 0u, stat = 0u;
    if (stop_confirm(b, &ctrl, &stat) != 0) {
        out->step = AGXW_G17_GPU_OFF_STEP_FW_STOP;
        out->control[0] = ctrl;
        out->status[0] = stat;
        return AGXW_G17_BOOT_ERR_TIMEOUT;
    }
    out->control[0] = ctrl;
    out->status[0] = stat;
    if (b->ops.on_power_state)
        b->ops.on_power_state(b->ops.context, 0u);

    if (power_domain_set(b, SGX_PMGR_GFX, PMGR_PS_OFF) != 0) {
        out->step = AGXW_G17_GPU_OFF_STEP_POWER;
        out->domain = SGX_PMGR_GFX;
        out->power_gfx = rd32(b, AGXW_G17_WINDOW_SGX, SGX_PMGR_GFX);
        return AGXW_G17_BOOT_ERR_POWER;
    }
    out->power_gfx = rd32(b, AGXW_G17_WINDOW_SGX, SGX_PMGR_GFX);

    if (power_domain_set(b, SGX_PMGR_GPX, PMGR_PS_OFF) != 0) {
        out->step = AGXW_G17_GPU_OFF_STEP_POWER;
        out->domain = SGX_PMGR_GPX;
        out->power_gpx = rd32(b, AGXW_G17_WINDOW_SGX, SGX_PMGR_GPX);
        return AGXW_G17_BOOT_ERR_POWER;
    }
    out->power_gpx = rd32(b, AGXW_G17_WINDOW_SGX, SGX_PMGR_GPX);

    b->powered_off = 1u;
    return 0;
}

int agxw_g16x_boot_set_effort(struct agxw_g17_boot *b, uint32_t effort)
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(b);
    if (st == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    if (effort > AGXW_G17_EFFORT_MAX)
        effort = AGXW_G17_EFFORT_MAX;
    st32_a(buf_u8(&st->region_c), AGXW_G16X_REGION_C_EFFORT_ZERO_OFF, 0u);
    st32_a(buf_u8(&st->region_c), AGXW_G16X_REGION_C_EFFORT_OFF, effort);
    clean_poc(b, buf_u8(&st->region_c) + (AGXW_G16X_REGION_C_EFFORT_OFF & ~63u), 64u);
    barrier(b);
    st->last_effort = effort;
    return 0;
}

int agxw_g16x_boot_read_perf(const struct agxw_g17_boot *b, struct agxw_g17_perf_snapshot *out)
{
    const struct agxw_g16x_boot_state *st = agxw_g16x_state_const(b);
    if (st == NULL || out == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));
    out->actual_pstate = st->stats_pstate;
    out->tgt_pstate = st->stats_pstate;
    out->max_pstate = 15u;
    out->max_freq_mhz = 1578u;
    out->freq_mhz = (st->stats_pstate == 0u) ? 338u : 1578u;
    out->gpu_power_mw = st->stats_power_mw;
    out->effort = st->last_effort;
    return 0;
}

static void capture_regs(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out, int live)
{
    memset(out, 0, sizeof(*out));
    out->magic = AGXW_G17_STOPPED_MAGIC;
    out->version = AGXW_G17_STOPPED_VERSION;
    out->size = sizeof(*out);
    if (live)
        out->flags |= AGXW_G17_STOPPED_LIVE;
    if (b->powered_off) {
        out->flags |= AGXW_G17_STOPPED_POWER_OFF;
        return;
    }
    out->cpu_control[0] = rd32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_CONTROL);
    out->cpu_status[0] = rd32(b, AGXW_G17_WINDOW_GFX, ASC_CPU_STATUS);
    out->power[0] = rd32(b, AGXW_G17_WINDOW_SGX, SGX_PMGR_GPX);
    out->power[1] = rd32(b, AGXW_G17_WINDOW_SGX, SGX_PMGR_GFX);
}

void agxw_g16x_boot_read_stopped(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    if (b == NULL || out == NULL)
        return;
    capture_regs(b, out, 0);
}

void agxw_g16x_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    if (b == NULL || out == NULL)
        return;
    capture_regs(b, out, 1);
}

/* ---------------- KSM Queue Registration & Work Publication ---------------- */

static uint64_t ksm_slot_descriptor(uint64_t ring_va, uint32_t data_master, uint8_t priority)
{
    uint64_t term = (3u * (4u - (uint64_t)priority) + 0x3feu) << 54;
    return (((uint64_t)data_master + 1u) << 60) | (ring_va & UINT64_C(0x000007ffffffffe0)) | term;
}

int agxw_g16x_boot_register_ksm_queue(struct agxw_g17_boot *b, uint8_t qid, uint64_t ring_va,
                                      uint32_t data_master, uint8_t priority)
{
    if (b == NULL || !b->running || b->faulted || qid > 127u || priority >= WORK_PRIORITIES ||
        data_master >= WORK_ENGINES || (ring_va & 0x1fu) != 0u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    uint64_t desc = ksm_slot_descriptor(ring_va, data_master, priority);
    uint64_t bit = UINT64_C(1) << (qid & 63u);
    uint64_t lo = (qid < 64u) ? bit : 0u;
    uint64_t hi = (qid < 64u) ? 0u : bit;
    uint32_t running_reg = (qid < 64u) ? KSM_RUNNING_LO : KSM_RUNNING_HI;
    uint64_t tag_desc = KSM_SLOT_DESCRIPTOR | KSM_MAILBOX_FLAGS | ((uint64_t)qid << 43);
    uint64_t tag_ts = KSM_SLOT_TIMESTAMP | KSM_MAILBOX_FLAGS | ((uint64_t)qid << 43);

    if ((rd64(b, AGXW_G17_WINDOW_SGX, running_reg) & bit) != 0u) {
        wr64(b, AGXW_G17_WINDOW_SGX, KSM_RUN_CLEAR + 8u, hi);
        wr64(b, AGXW_G17_WINDOW_SGX, KSM_RUN_CLEAR, lo);
    }

    /* regs.rs::register_ksm_queue mailbox write + readback + direct fallback. */
    wr64(b, AGXW_G17_WINDOW_SGX, KSM_MAILBOX_TAG, tag_desc);
    wr64(b, AGXW_G17_WINDOW_SGX, KSM_MAILBOX_DATA, desc);
    wr64(b, AGXW_G17_WINDOW_SGX, KSM_MAILBOX_TAG, tag_ts);
    (void)rd64(b, AGXW_G17_WINDOW_SGX, KSM_MAILBOX_DATA);
    wr64(b, AGXW_G17_WINDOW_SGX, KSM_MAILBOX_TAG, tag_desc);
    uint64_t rb = rd64(b, AGXW_G17_WINDOW_SGX, KSM_MAILBOX_DATA);
    if (rb != desc) {
        wr64(b, AGXW_G17_WINDOW_SGX, KSM_SELECT, (uint64_t)qid);
        wr64(b, AGXW_G17_WINDOW_SGX, (uint32_t)KSM_SLOT_DESCRIPTOR, desc);
        rb = rd64(b, AGXW_G17_WINDOW_SGX, (uint32_t)KSM_SLOT_DESCRIPTOR);
    }
    if (rb != desc)
        return fail(b, AGXW_G17_BOOT_ERR_PROTOCOL, rb);

    if ((rd64(b, AGXW_G17_WINDOW_SGX, running_reg) & bit) == 0u) {
        wr64(b, AGXW_G17_WINDOW_SGX, KSM_RUN_SET + 8u, hi);
        wr64(b, AGXW_G17_WINDOW_SGX, KSM_RUN_SET, lo);
    }
    wr64(b, AGXW_G17_WINDOW_SGX, KSM_MAILBOX_TAG, tag_ts);
    (void)rd64(b, AGXW_G17_WINDOW_SGX, KSM_MAILBOX_DATA);
    return 0;
}

int agxw_g16x_boot_work_counters(struct agxw_g17_boot *b, uint32_t data_master, uint8_t priority,
                                 uint32_t out[3])
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(b);
    if (st == NULL || out == NULL || data_master >= WORK_ENGINES || priority >= WORK_PRIORITIES)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    uint32_t ch = work_channel_index(data_master, priority);
    uint32_t off = work_state_offset(ch);
    out[0] = ld32_a(buf_u8(&st->cluster), off + 0x00u);
    out[1] = ld32_a(buf_u8(&st->cluster), off + 0x10u);
    out[2] = ld32_a(buf_u8(&st->cluster), off + 0x20u);
    return 0;
}

int agxw_g16x_boot_publish_work(struct agxw_g17_boot *b, uint32_t data_master, uint8_t priority,
                                uint64_t queue_va, uint8_t qid, uint16_t items_end, int first,
                                uint32_t *out_producer)
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(b);
    if (st == NULL || !b->running || b->faulted || data_master >= WORK_ENGINES ||
        priority >= WORK_PRIORITIES || qid > 127u)
        return AGXW_G17_BOOT_ERR_ARGUMENT;

    uint32_t ch = work_channel_index(data_master, priority);
    uint32_t st_off = work_state_offset(ch);
    uint32_t ring_base = work_ring_offset(ch);

    uint32_t prod = st->work_producer[ch];
    uint32_t next = (prod + 1u) % WORK_RING_SLOTS;
    uint32_t c0 = ld32_a(buf_u8(&st->cluster), st_off + 0x00u);
    uint32_t c1 = ld32_a(buf_u8(&st->cluster), st_off + 0x10u);
    if (next == c0 || next == c1)
        return AGXW_G17_BOOT_ERR_BUSY;

    /* WorkSlot (0x18 bytes, g17/fw/channels.rs:537). */
    size_t slot_off = (size_t)ring_base + (size_t)prod * WORK_SLOT_SIZE;
    uint8_t *bundle = buf_u8(&st->bundle);
    put64_le(bundle, slot_off + 0x00u, 0u);
    put64_le(bundle, slot_off + 0x08u, queue_va);
    put32_le(bundle, slot_off + 0x10u, data_master);
    put16_le(bundle, slot_off + 0x14u, items_end);
    bundle[slot_off + 0x16u] = qid;
    bundle[slot_off + 0x17u] = first ? 1u : 0u;
    clean_poc(b, bundle + (slot_off & ~63u), 64u);

    barrier(b);
    st32_a(buf_u8(&st->cluster), st_off + 0x20u, next);
    clean_poc(b, buf_u8(&st->cluster) + st_off, 0x40u);
    st->work_producer[ch] = next;
    barrier(b);

    if (out_producer)
        *out_producer = next;

    uint64_t db = (UINT64_C(0x83) << MSG_TYPE_SHIFT) | ((uint64_t)priority << 2) | data_master;
    return mbox_send(b, EP_DOORBELL, db);
}

int agxw_g16x_boot_take_tvb_grow(struct agxw_g17_boot *b, struct agxw_g16x_tvb_grow_request *out)
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(b);
    if (st == NULL || out == NULL || st->tvb_count == 0u)
        return 0;
    *out = st->tvb_queue[0];
    for (uint32_t i = 1u; i < st->tvb_count; i++)
        st->tvb_queue[i - 1u] = st->tvb_queue[i];
    st->tvb_count--;
    return 1;
}

int agxw_g16x_boot_reply_tvb_grow(struct agxw_g17_boot *b,
                                  const struct agxw_g16x_tvb_grow_request *req, int grew)
{
    if (req == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    uint8_t rec[DEVCTL_RECORD_SIZE];
    memset(rec, 0, sizeof(rec));
    put32_le(rec, 0x00u, DEVCTL_OP_TVB_GROW_REPLY);
    put32_le(rec, 0x04u, grew ? 1u : 0u);
    put32_le(rec, 0x08u, req->buffer_slot);
    put32_le(rec, 0x0cu, (uint32_t)req->vm_slot);
    put32_le(rec, 0x10u, req->counter);
    put32_le(rec, 0x14u, req->subpipe);
    put64_le(rec, 0x18u, req->halt_count);
    return send_devctl(b, rec, 1);
}

int agxw_g16x_boot_recover(struct agxw_g17_boot *b, int request_host,
                           void (*on_halted)(void *ctx), void *ctx)
{
    struct agxw_g16x_boot_state *st = agxw_g16x_state(b);
    if (st == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;

    uint8_t *statb = buf_u8(&st->cluster) + AGXW_G16X_STATUS_B_OFF;
    uint32_t state = ld32_a(statb, AGXW_G16X_STATB_RECOVERY_STATE);

    if (request_host && state == 0u) {
        st32_a(statb, AGXW_G16X_STATB_HOST_RECOVERY, 1u);
        clean_poc(b, statb + AGXW_G16X_STATB_HOST_RECOVERY, 64u);
        barrier(b);
        int rc = mbox_send(b, EP_DOORBELL, UINT64_C(0x86) << MSG_TYPE_SHIFT);
        if (rc != 0)
            return rc;
    }

    /* Wait for state == 1 (halted) or state == 3 (ready to resume). */
    uint64_t start = ticks(b);
    uint64_t limit = (uint64_t)RECOVER_HALT_US * ticks_per_us(b);
    for (uint32_t i = 0u; i < 2000u; i++) {
        (void)agxw_g16x_boot_poll(b);
        state = ld32_a(statb, AGXW_G16X_STATB_RECOVERY_STATE);
        if (state == 1u || state == 3u)
            break;
        if (b->ops.counter && (ticks(b) - start) >= limit)
            break;
        sleep_us(b, 1000u);
    }

    if (state == 1u) {
        st->last_recovery_epoch = ld64_a(statb, AGXW_G16X_STATB_RECOVERY_EPOCH);
        if (on_halted)
            on_halted(ctx);
        barrier(b);
        st32_a(statb, AGXW_G16X_STATB_RECOVERY_STATE, 2u);
        clean_poc(b, statb + AGXW_G16X_STATB_RECOVERY_STATE, 64u);
        barrier(b);

        start = ticks(b);
        limit = (uint64_t)RECOVER_RESET_US * ticks_per_us(b);
        for (uint32_t i = 0u; i < 5000u; i++) {
            (void)agxw_g16x_boot_poll(b);
            state = ld32_a(statb, AGXW_G16X_STATB_RECOVERY_STATE);
            if (state == 3u)
                break;
            if (b->ops.counter && (ticks(b) - start) >= limit)
                break;
            sleep_us(b, 1000u);
        }
    }

    if (state != 3u) {
        st->recoveries_failed++;
        return AGXW_G17_BOOT_ERR_TIMEOUT;
    }

    st32_a(statb, AGXW_G16X_STATB_HOST_RECOVERY, 0u);
    barrier(b);
    st32_a(statb, AGXW_G16X_STATB_RECOVERY_STATE, 0u);
    clean_poc(b, statb + AGXW_G16X_STATB_RECOVERY_STATE, 64u);
    barrier(b);
    st->recoveries_ok++;
    return 0;
}
