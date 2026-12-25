/* SPDX-License-Identifier: MIT */
/*
 * T6050 (J714s / Apple M5 Pro) combo-PHY native register sequences.
 * Derived from MIT-licensed aurora-silicon/linux drivers/phy/apple/usb-t6050/
 * headers: apple_t6050_usb3_bist.h, apple_t6050_usb3_pipe.h,
 * apple_t6050_usb_phy.h, and apple_t6050_cio_phy.h.
 */
#ifndef APPLE_TYPEC_T6050_PHY_H
#define APPLE_TYPEC_T6050_PHY_H

#include <stddef.h>
#include <stdint.h>

/* Core-relative offsets for T6050 atc-phy{p} reg[2..43] (CoreSpan = 0x254000). */
#define T6050_ATC_FW_DATA_OFF       0x0C0000u
#define T6050_ATC_FW_DATA_SIZE      0x010000u
#define T6050_ATC_FW_IOVA_BASE      0x10000000ULL
#define T6050_ATC_CPU_CTRL_BANK_OFF 0x140000u
#define T6050_ATC_CPU_CONTROL       0x28u
#define T6050_ATC_CPU_RUN           (1u << 4)
#define T6050_ATC_MBOX_OFF          0x148000u
#define T6050_ATC_RESET_OFF         0x200000u
#define T6050_ATC_FABRIC_OFF        0x244000u
#define T6050_ATC_COMMON_CFG_OFF    0x250000u

/* PMGR power domain physical addresses on T6050:
 * - ATC{p}_USB_AON/USB/PHYMXWRAP sit in ps_group[2] (NUB PMGR base 0x288300000).
 * - ATC{p}_COMMON sits in ps_group[0] (SOC PMGR base 0x280600000). */
#define T6050_PMGR_USB_AON_PA(p)    (0x288300148ULL + (uint64_t)(p) * 0x18ULL)
#define T6050_PMGR_USB_PA(p)        (0x288300150ULL + (uint64_t)(p) * 0x18ULL)
#define T6050_PMGR_PHYMXWRAP_PA(p)  (0x288300158ULL + (uint64_t)(p) * 0x18ULL)

static inline uint64_t AppleTypeCT6050CommonPmgrPa(uint32_t port)
{
    static const uint64_t kCommon[4] = {
        0x280600208ULL, 0x280600210ULL, 0x280600238ULL, 0x280600240ULL
    };
    return (port < 4u) ? kCommon[port] : 0ULL;
}

static inline uint32_t AppleTypeCT6050CoreBankOffset(unsigned int bank)
{
    switch (bank) {
    case 2:  return 0x000000u;
    case 3:  return 0x000400u;
    case 4:  return 0x000800u;
    case 5:  return 0x000A00u;
    case 6:  return 0x001000u;
    case 7:  return 0x003000u;
    case 8:  return 0x003200u;
    case 9:  return 0x003800u;
    case 10: return 0x003A00u;
    case 14: return 0x007000u;
    case 16: return 0x009000u;
    case 18: return 0x00B000u;
    case 19: return 0x00C000u;
    case 20: return 0x00D000u;
    case 21: return 0x00E000u;
    case 22: return 0x00F000u;
    case 25: return 0x019000u;
    case 27: return 0x01B000u;
    case 28: return 0x01C000u;
    case 29: return 0x01D000u;
    case 30: return 0x01E000u;
    case 31: return 0x01F000u;
    case 33: return 0x028000u;
    case 34: return 0x028400u;
    case 35: return 0x029000u;
    case 38: return T6050_ATC_CPU_CTRL_BANK_OFF;
    case 39: return T6050_ATC_RESET_OFF;
    case 40: return T6050_ATC_FABRIC_OFF;
    case 43: return T6050_ATC_COMMON_CFG_OFF;
    default: return 0xFFFFFFFFu;
    }
}

struct apple_t6050_usb_io {
    void *context;
    unsigned int (*read)(void *, unsigned int bank, unsigned int offset);
    void (*write)(void *, unsigned int bank, unsigned int offset, unsigned int value);
    int (*poll)(void *, unsigned int bank, unsigned int offset, unsigned int mask, unsigned int value, unsigned int usec);
    void (*delay)(void *, unsigned int usec);
};

static inline void apple_t6050_usb_mask(const struct apple_t6050_usb_io *io, unsigned int bank, unsigned int offset, unsigned int mask, unsigned int value)
{
    io->write(io->context, bank, offset, (io->read(io->context, bank, offset) & ~mask) | value);
}

static inline int apple_t6050_usb_bist_off(const struct apple_t6050_usb_io *io)
{
    apple_t6050_usb_mask(io, 35, 0x110, 0x660, 0x0);
    apple_t6050_usb_mask(io, 35, 0x4, 0x8, 0x8);
    apple_t6050_usb_mask(io, 35, 0x4, 0x8, 0x0);
    apple_t6050_usb_mask(io, 35, 0x4, 0x1, 0x0);
    return 0;
}

static inline int apple_t6050_usb_bist_on(const struct apple_t6050_usb_io *io)
{
    apple_t6050_usb_mask(io, 35, 0x4, 0x1, 0x1);
    apple_t6050_usb_mask(io, 35, 0x10c, 0x1e100000, 0x4100000);
    apple_t6050_usb_mask(io, 35, 0x110, 0x660, 0x220);
    apple_t6050_usb_mask(io, 35, 0x4, 0x8, 0x8);
    apple_t6050_usb_mask(io, 35, 0x4, 0x8, 0x0);
    if (io->poll(io->context, 35, 0x104, 0x100, 0x0, 20000)) return -1;
    apple_t6050_usb_mask(io, 35, 0x8, 0x20, 0x20);
    apple_t6050_usb_mask(io, 35, 0x8, 0x20, 0x0);
    apple_t6050_usb_mask(io, 35, 0x10c, 0x1e000000, 0x6000000);
    apple_t6050_usb_mask(io, 35, 0x110, 0x600, 0x200);
    apple_t6050_usb_mask(io, 35, 0x4, 0x8, 0x8);
    apple_t6050_usb_mask(io, 35, 0x4, 0x8, 0x0);
    if (io->poll(io->context, 35, 0x104, 0x40, 0x40, 130000)) return -1;
    if (io->poll(io->context, 35, 0x104, 0x100, 0x0, 1000)) return -1;
    apple_t6050_usb_mask(io, 35, 0x8, 0x20, 0x20);
    apple_t6050_usb_mask(io, 35, 0x8, 0x20, 0x0);
    return 0;
}

static inline int
apple_t6050_usb3_pipe_cold_dummy(const struct apple_t6050_usb_io *io)
{
    unsigned int mux;
    if (!io || !io->read || !io->write || !io->delay)
        return -1;
    if (io->read(io->context, 44, 0x1c) & 1)
        return -1;
    mux = io->read(io->context, 44, 0x0c) & 0x73;
    if (mux != 0 && (mux & 3) != 2)
        return -1;
    if (mux == 0x42)
        return 0;
    apple_t6050_usb_mask(io, 44, 0x0c, 0x70, 0);
    io->delay(io->context, 10);
    apple_t6050_usb_mask(io, 44, 0x0c, 3, 2);
    io->delay(io->context, 10);
    apple_t6050_usb_mask(io, 44, 0x0c, 0x70, 0x40);
    io->delay(io->context, 10);
    return (io->read(io->context, 44, 0x0c) & 0x73) == 0x42 ? 0 : -1;
}

static inline int
apple_t6050_usb3_pipe_switch(const struct apple_t6050_usb_io *io)
{
    unsigned int aon, mux;
    int result = -1, locked = 0, bist = 0;

    if (!io || !io->read || !io->write || !io->poll || !io->delay)
        return -1;
    aon = io->read(io->context, 44, 0x1c);
    mux = io->read(io->context, 44, 0x0c) & 0x73;
    if (!(aon & 1) || (mux != 0x42 && mux != 0x10))
        return -2;

    apple_t6050_usb_mask(io, 44, 0x04, 0x0e, 0);
    apple_t6050_usb_mask(io, 44, 0x00, 1, 1);
    apple_t6050_usb_mask(io, 44, 0x10, 1, 1);
    locked = 1;
    io->poll(io->context, 44, 0x14, 1, 1, 6000);

    bist = 1;
    result = -4;
    if (apple_t6050_usb_bist_on(io))
        goto out;
    apple_t6050_usb_mask(io, 44, 0x20, 0x100f, 3);
    result = -5;
    if (io->poll(io->context, 44, 0x20, 0xf, 3, 1000))
        goto out;
    result = -6;
    if (apple_t6050_usb_bist_off(io))
        goto out;
    bist = 0;

    apple_t6050_usb_mask(io, 44, 0x0c, 0x70, 0);
    io->delay(io->context, 5);
    apple_t6050_usb_mask(io, 44, 0x0c, 0x73, 0);
    apple_t6050_usb_mask(io, 44, 0x0c, 0x73, 0x10);
    result = (io->read(io->context, 44, 0x0c) & 0x73) == 0x10 ? 0 : -7;

out:
    if (bist && apple_t6050_usb_bist_off(io))
        result = -8;
    apple_t6050_usb_mask(io, 44, 0x00, 5, 0);
    if (locked) {
        apple_t6050_usb_mask(io, 44, 0x10, 1, 0);
        io->poll(io->context, 44, 0x14, 1, 0, 6000);
    }
    return result;
}

static inline int
apple_t6050_usb3_pipe_tunnel(const struct apple_t6050_usb_io *io)
{
    unsigned int mux;
    int locked;

    if (!io || !io->read || !io->write || !io->poll || !io->delay)
        return -1;
    mux = io->read(io->context, 44, 0x0c) & 0x73;
    if (mux == 0x21)
        return 0;
    if (mux != 0x42)
        return -2;
    locked = io->read(io->context, 44, 0x1c) & 1;

    apple_t6050_usb_mask(io, 44, 0x04, 0x0e, 0);
    apple_t6050_usb_mask(io, 44, 0x00, 1, 1);
    if (locked) {
        apple_t6050_usb_mask(io, 44, 0x10, 1, 1);
        io->poll(io->context, 44, 0x14, 1, 1, 6000);
    }
    apple_t6050_usb_mask(io, 44, 0x0c, 0x70, 0);
    io->delay(io->context, 5);
    apple_t6050_usb_mask(io, 44, 0x0c, 3, 1);
    apple_t6050_usb_mask(io, 44, 0x0c, 0x70, 0x20);
    apple_t6050_usb_mask(io, 44, 0x00, 1, 0);
    apple_t6050_usb_mask(io, 44, 0x00, 4, 0);
    if (locked) {
        apple_t6050_usb_mask(io, 44, 0x10, 1, 0);
        io->poll(io->context, 44, 0x14, 1, 0, 6000);
    }
    return (io->read(io->context, 44, 0x0c) & 0x73) == 0x21 ? 0 : -7;
}

static inline int
apple_t6050_usb3_pipe_stop(const struct apple_t6050_usb_io *io,
                           int (*quiesce)(void *), void *context)
{
    unsigned int mux;
    int result = -1;

    if (!io || !io->read || !io->write || !io->poll || !io->delay || !quiesce)
        return -1;
    mux = io->read(io->context, 44, 0x0c) & 0x73;
    if (mux != 0x10 && mux != 0x21 && mux != 0x42)
        return -1;
    apple_t6050_usb_mask(io, 44, 0x04, 0x0e, 0);
    apple_t6050_usb_mask(io, 44, 0x00, 1, 1);
    apple_t6050_usb_mask(io, 44, 0x00, 4, 4);
    apple_t6050_usb_mask(io, 44, 0x10, 1, 1);
    io->poll(io->context, 44, 0x14, 1, 1, 150000);
    if (quiesce(context))
        goto out;
    apple_t6050_usb_mask(io, 44, 0x20, 0x100f, 0x1002);
    if (io->poll(io->context, 44, 0x20, 0xf, 2, 1000))
        goto out;
    apple_t6050_usb_mask(io, 44, 0x0c, 0x70, 0);
    io->delay(io->context, 5);
    apple_t6050_usb_mask(io, 44, 0x0c, 3, 2);
    apple_t6050_usb_mask(io, 44, 0x0c, 0x70, 0x40);
    result = (io->read(io->context, 44, 0x0c) & 0x73) == 0x42 ? 0 : -1;
out:
    apple_t6050_usb_mask(io, 44, 0x00, 1, 0);
    apple_t6050_usb_mask(io, 44, 0x00, 4, 0);
    apple_t6050_usb_mask(io, 44, 0x10, 1, 0);
    if (io->poll(io->context, 44, 0x14, 1, 0, 6000))
        result = -1;
    return result;
}

struct apple_t6050_usb_platform {
    const struct apple_t6050_usb_io *io;
    void *context;
    int (*wrapper_power)(void *, unsigned int);
    int (*firmware)(void *, unsigned int);
    int (*tunable)(void *, unsigned int, const char *);
    void (*pause_ns)(void *, unsigned int);
};

enum apple_t6050_usb_op {
    T6050_MASK,
    T6050_POLL,
    T6050_DELAY,
    T6050_POWER,
    T6050_FIRMWARE,
    T6050_TUNABLE
};

struct apple_t6050_usb_step {
    unsigned int op, bank, offset, mask, value, timeout;
    const char *name;
};

static const struct apple_t6050_usb_step apple_t6050_usb2_host[] = {
    { T6050_TUNABLE, 0, 0x0, 0x0, 0x0, 0, "tunable_USB2PHY_DFLT" },
    { T6050_TUNABLE, 0, 0x0, 0x0, 0x0, 0, "tunable_USB2PHY_HOST" },
    { T6050_DELAY, 0, 0x0, 0x0, 0x2710, 0, NULL },
    { T6050_MASK, 0, 0x4, 0x8, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL },
    { T6050_MASK, 0, 0x4, 0x1, 0x0, 0, NULL },
    { T6050_MASK, 0, 0x4, 0x2, 0x0, 0, NULL },
    { T6050_MASK, 1, 0x0, 0x9, 0x9, 0, NULL },
    { T6050_MASK, 0, 0x4, 0x4, 0x4, 0, NULL },
    { T6050_MASK, 0, 0x1c, 0x20000000, 0x0, 0, NULL },
    { T6050_MASK, 0, 0x1c, 0x40000000, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1e, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1388, 0, NULL },
    { T6050_MASK, 0, 0x0, 0x7, 0x2, 0, NULL },
};

static const struct apple_t6050_usb_step apple_t6050_usb3_init_normal[] = {
    { T6050_MASK, 39, 0x0, 0x1, 0x1, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x1, 0x1, 1000, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x2, 0x2, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x2, 0x2, 1000, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x4, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_POWER, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x2c, 0x1, 0x0, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x100, 0x0, 1000, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x8, 0x8, 0, NULL },
    { T6050_TUNABLE, 41, 0x0, 0x0, 0x0, 0, "tunable_ATC0AXI2AF" },
    { T6050_TUNABLE, 40, 0x0, 0x0, 0x0, 0, "tunable_ATC_FABRIC" },
    { T6050_TUNABLE, 43, 0x0, 0x0, 0x0, 0, "tunable_ATC_COMMON_CFG" },
    { T6050_TUNABLE, 42, 0x0, 0x0, 0x0, 0, "tunable_ATC0AXI2AF_LIOA" },
    { T6050_TUNABLE, 20, 0x0, 0x0, 0x0, 0, "tunable_LN0_RX_CFG_TX_OF_RXCLK" },
    { T6050_TUNABLE, 29, 0x0, 0x0, 0x0, 0, "tunable_LN1_RX_CFG_TX_OF_RXCLK" },
    { T6050_TUNABLE, 18, 0x0, 0x0, 0x0, 0, "tunable_LN0_RX_EQ_DFLT" },
    { T6050_TUNABLE, 27, 0x0, 0x0, 0x0, 0, "tunable_LN1_RX_EQ_DFLT" },
    { T6050_TUNABLE, 5, 0x0, 0x0, 0x0, 0, "tunable_AUS40CMN_SHM" },
    { T6050_TUNABLE, 8, 0x0, 0x0, 0x0, 0, "tunable_AUSPLL_CORE" },
    { T6050_TUNABLE, 10, 0x0, 0x0, 0x0, 0, "tunable_CIO4PLL_CORE" },
    { T6050_MASK, 4, 0x0, 0x3f0, 0x1c0, 0, NULL },
    { T6050_MASK, 4, 0x18, 0xf000, 0x3000, 0, NULL },
    { T6050_MASK, 9, 0x88, 0xff, 0x27, 0, NULL },
    { T6050_MASK, 33, 0x4, 0x38, 0x8, 0, NULL },
    { T6050_MASK, 10, 0xdc, 0x3ff0, 0x1760, 0, NULL },
    { T6050_MASK, 21, 0xcc, 0x1f80000, 0x380000, 0, NULL },
    { T6050_MASK, 30, 0xcc, 0x1f80000, 0x380000, 0, NULL },
    { T6050_MASK, 20, 0x90, 0x1f80000, 0x380000, 0, NULL },
    { T6050_MASK, 29, 0x90, 0x1f80000, 0x380000, 0, NULL },
    { T6050_TUNABLE, 8, 0x0, 0x0, 0x0, 0, "tunable_AUSPLL_CORE" },
    { T6050_MASK, 2, 0x6c, 0x28000fc, 0x44, 0, NULL },
    { T6050_MASK, 2, 0x78, 0x1ffff, 0x110, 0, NULL },
    { T6050_MASK, 2, 0x6c, 0x3, 0x2, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x2a, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x10, 0x4, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x10, 0x40, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x10000, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x100, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x1000, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x40, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x4, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x400, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x8, 0x2, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL },
    { T6050_MASK, 38, 0x40, 0x1, 0x1, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL },
    { T6050_FIRMWARE, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1388, 0, NULL },
    { T6050_POLL, 2, 0x260, 0x400, 0x400, 1000000, NULL },
    { T6050_MASK, 39, 0x0, 0x10, 0x10, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x64, 0, NULL },
};

static const struct apple_t6050_usb_step apple_t6050_usb3_init_reverse[] = {
    { T6050_MASK, 39, 0x0, 0x1, 0x1, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x1, 0x1, 1000, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x2, 0x2, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x2, 0x2, 1000, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x4, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_POWER, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x2c, 0x1, 0x0, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x100, 0x0, 1000, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x8, 0x8, 0, NULL },
    { T6050_TUNABLE, 41, 0x0, 0x0, 0x0, 0, "tunable_ATC0AXI2AF" },
    { T6050_TUNABLE, 40, 0x0, 0x0, 0x0, 0, "tunable_ATC_FABRIC" },
    { T6050_TUNABLE, 43, 0x0, 0x0, 0x0, 0, "tunable_ATC_COMMON_CFG" },
    { T6050_TUNABLE, 42, 0x0, 0x0, 0x0, 0, "tunable_ATC0AXI2AF_LIOA" },
    { T6050_TUNABLE, 20, 0x0, 0x0, 0x0, 0, "tunable_LN0_RX_CFG_TX_OF_RXCLK" },
    { T6050_TUNABLE, 29, 0x0, 0x0, 0x0, 0, "tunable_LN1_RX_CFG_TX_OF_RXCLK" },
    { T6050_TUNABLE, 18, 0x0, 0x0, 0x0, 0, "tunable_LN0_RX_EQ_DFLT" },
    { T6050_TUNABLE, 27, 0x0, 0x0, 0x0, 0, "tunable_LN1_RX_EQ_DFLT" },
    { T6050_TUNABLE, 5, 0x0, 0x0, 0x0, 0, "tunable_AUS40CMN_SHM" },
    { T6050_TUNABLE, 8, 0x0, 0x0, 0x0, 0, "tunable_AUSPLL_CORE" },
    { T6050_TUNABLE, 10, 0x0, 0x0, 0x0, 0, "tunable_CIO4PLL_CORE" },
    { T6050_MASK, 4, 0x0, 0x3f0, 0x1c0, 0, NULL },
    { T6050_MASK, 4, 0x18, 0xf000, 0x3000, 0, NULL },
    { T6050_MASK, 9, 0x88, 0xff, 0x27, 0, NULL },
    { T6050_MASK, 33, 0x4, 0x38, 0x8, 0, NULL },
    { T6050_MASK, 10, 0xdc, 0x3ff0, 0x1760, 0, NULL },
    { T6050_MASK, 21, 0xcc, 0x1f80000, 0x380000, 0, NULL },
    { T6050_MASK, 30, 0xcc, 0x1f80000, 0x380000, 0, NULL },
    { T6050_MASK, 20, 0x90, 0x1f80000, 0x380000, 0, NULL },
    { T6050_MASK, 29, 0x90, 0x1f80000, 0x380000, 0, NULL },
    { T6050_TUNABLE, 8, 0x0, 0x0, 0x0, 0, "tunable_AUSPLL_CORE" },
    { T6050_MASK, 2, 0x6c, 0x14000fc, 0x28, 0, NULL },
    { T6050_MASK, 2, 0x78, 0x1ffff, 0x111, 0, NULL },
    { T6050_MASK, 2, 0x6c, 0x3, 0x2, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x2a, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x10, 0x8, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x10, 0x80, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x20000, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x200, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x2000, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x80, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x8, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x800, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x8, 0x2, 0x2, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL },
    { T6050_MASK, 38, 0x40, 0x1, 0x1, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL },
    { T6050_FIRMWARE, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1388, 0, NULL },
    { T6050_POLL, 2, 0x260, 0x400, 0x400, 1000000, NULL },
    { T6050_MASK, 39, 0x0, 0x10, 0x10, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x64, 0, NULL },
};

static const struct apple_t6050_usb_step apple_t6050_usb3_shutdown[] = {
    { T6050_MASK, 35, 0x4, 0x1, 0x1, 0, NULL },
    { T6050_MASK, 35, 0x10c, 0x100000, 0x0, 0, NULL },
    { T6050_MASK, 35, 0x110, 0x60, 0x20, 0, NULL },
    { T6050_MASK, 35, 0x4, 0x8, 0x8, 0, NULL },
    { T6050_MASK, 35, 0x4, 0x8, 0x0, 0, NULL },
    { T6050_POLL, 35, 0x104, 0x100, 0x100, 1000000, NULL },
    { T6050_MASK, 35, 0x10c, 0x1e000000, 0x4000000, 0, NULL },
    { T6050_MASK, 35, 0x110, 0x600, 0x200, 0, NULL },
    { T6050_MASK, 35, 0x4, 0x8, 0x8, 0, NULL },
    { T6050_MASK, 35, 0x4, 0x8, 0x0, 0, NULL },
    { T6050_POLL, 35, 0x104, 0x100, 0x100, 1000000, NULL },
    { T6050_MASK, 35, 0x4, 0x1, 0x0, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x100, 0x100, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x1, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x10, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x200, 0x200, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x2, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0x120, 0x20, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 5, 0x0, 0x2, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x10, 0x10, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x1, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x4, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0xc8, 0, NULL },
    { T6050_FIRMWARE, 0, 0x0, 0x0, 0x0, 0, NULL },
    { T6050_POWER, 0, 0x0, 0x0, 0x0, 0, NULL },
    { T6050_MASK, 39, 0x2c, 0x1, 0x1, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x100, 0x100, 1000, NULL },
    { T6050_MASK, 39, 0x0, 0x10, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x8, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x4, 0x4, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x2, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x2, 0x0, 1000, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x1, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x1, 0x0, 1000, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x8, 0x1, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
};

static inline int
apple_t6050_usb_phy_run(const struct apple_t6050_usb_platform *p,
                        const struct apple_t6050_usb_step *steps, unsigned int count)
{
    if (!p || !p->io || !p->io->read || !p->io->write ||
        !p->io->poll || !p->io->delay || !p->wrapper_power ||
        !p->firmware || !p->tunable)
        return -1;
    for (unsigned int i = 0; i < count; i++) {
        const struct apple_t6050_usb_step *s = &steps[i];
        int ret = 0;
        switch (s->op) {
        case T6050_MASK:
            apple_t6050_usb_mask(p->io, s->bank, s->offset, s->mask, s->value);
            break;
        case T6050_POLL:
            ret = p->io->poll(p->io->context, s->bank, s->offset,
                              s->mask, s->value, s->timeout);
            break;
        case T6050_DELAY:
            p->io->delay(p->io->context, s->value);
            break;
        case T6050_POWER:
            ret = p->wrapper_power(p->context, s->value);
            break;
        case T6050_FIRMWARE:
            ret = p->firmware(p->context, s->value);
            break;
        case T6050_TUNABLE:
            ret = p->tunable(p->context, s->bank, s->name);
            break;
        default:
            return -1;
        }
        if (ret)
            return ret;
    }
    return 0;
}

#define APPLE_T6050_USB_RUN(p, steps) \
    apple_t6050_usb_phy_run((p), (steps), (unsigned int)(sizeof(steps) / sizeof((steps)[0])))

static inline int apple_t6050_usb2_stop(const struct apple_t6050_usb_platform *p)
{
    if (!p || !p->io || !p->io->read || !p->io->write ||
        !p->io->delay || !p->pause_ns)
        return -1;
    if (!(p->io->read(p->io->context, 0, 4) & 2)) {
        apple_t6050_usb_mask(p->io, 0, 4, 2, 2);
        p->io->delay(p->io->context, 5000);
    }
    apple_t6050_usb_mask(p->io, 0, 0, 7, 4);
    apple_t6050_usb_mask(p->io, 0, 4, 8, 8);
    apple_t6050_usb_mask(p->io, 0, 4, 1, 1);
    apple_t6050_usb_mask(p->io, 0, 0x1c, 0x20000000, 0x20000000);
    apple_t6050_usb_mask(p->io, 0, 0x1c, 0x40000000, 0x40000000);
    p->pause_ns(p->context, 500);
    return 0;
}

#define APPLE_T6050_CIO_POWERUP \
    { T6050_MASK, 39, 0x0, 0x1, 0x1, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_POLL, 39, 0x4, 0x1, 0x1, 1000, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 39, 0x0, 0x2, 0x2, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_POLL, 39, 0x4, 0x2, 0x2, 1000, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 39, 0x0, 0x4, 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_POWER, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 39, 0x2c, 0x1, 0x0, 0, NULL }, \
    { T6050_POLL, 39, 0x4, 0x100, 0x0, 1000, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 39, 0x0, 0x8, 0x8, 0, NULL }

#define APPLE_T6050_CIO_TUNABLES \
    { T6050_TUNABLE, 41, 0x0, 0x0, 0x0, 0, "tunable_ATC0AXI2AF" }, \
    { T6050_TUNABLE, 40, 0x0, 0x0, 0x0, 0, "tunable_ATC_FABRIC" }, \
    { T6050_TUNABLE, 43, 0x0, 0x0, 0x0, 0, "tunable_ATC_COMMON_CFG" }, \
    { T6050_TUNABLE, 42, 0x0, 0x0, 0x0, 0, "tunable_ATC0AXI2AF_LIOA" }, \
    { T6050_TUNABLE, 20, 0x0, 0x0, 0x0, 0, "tunable_LN0_RX_CFG_TX_OF_RXCLK" }, \
    { T6050_TUNABLE, 29, 0x0, 0x0, 0x0, 0, "tunable_LN1_RX_CFG_TX_OF_RXCLK" }, \
    { T6050_TUNABLE, 18, 0x0, 0x0, 0x0, 0, "tunable_LN0_RX_EQ_DFLT" }, \
    { T6050_TUNABLE, 27, 0x0, 0x0, 0x0, 0, "tunable_LN1_RX_EQ_DFLT" }, \
    { T6050_TUNABLE, 5, 0x0, 0x0, 0x0, 0, "tunable_AUS40CMN_SHM" }, \
    { T6050_TUNABLE, 8, 0x0, 0x0, 0x0, 0, "tunable_AUSPLL_CORE" }, \
    { T6050_TUNABLE, 10, 0x0, 0x0, 0x0, 0, "tunable_CIO4PLL_CORE" }, \
    { T6050_TUNABLE, 3, 0x0, 0x0, 0x0, 0, "tunable_UC_REGS_CIO_DFLT" }, \
    { T6050_TUNABLE, 16, 0x0, 0x0, 0x0, 0, "tunable_LN0_RX_TOP_CIO_DFLT" }, \
    { T6050_TUNABLE, 25, 0x0, 0x0, 0x0, 0, "tunable_LN1_RX_TOP_CIO_DFLT" }, \
    { T6050_TUNABLE, 18, 0x0, 0x0, 0x0, 0, "tunable_LN0_RX_EQ_CIO_DFLT" }, \
    { T6050_TUNABLE, 27, 0x0, 0x0, 0x0, 0, "tunable_LN1_RX_EQ_CIO_DFLT" }

#define APPLE_T6050_CIO_XBAR(reverse) \
    { T6050_MASK, 2, 0x6c, 0xfc, 0x0, 0, NULL }, \
    { T6050_MASK, 2, 0x78, 0x1f, (reverse), 0, NULL }, \
    { T6050_MASK, 2, 0x6c, 0x3, 0x2, 0, NULL }

#define APPLE_T6050_CIO_LANE(l) \
    { T6050_MASK, 2, 0x10, 0x10 << (l), 0x10 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0x10, 0x40 << (l), 0x40 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0x10, 0x1 << (l), 0x1 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0x10, 0x4 << (l), 0x4 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0xc, 0x400 << (l), 0x400 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0xc, 0x1000 << (l), 0x1000 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0xc, 0x40 << (l), 0x40 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0xc, 0x100 << (l), 0x100 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0xc, 0x4000 << (l), 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0xc, 0x10000 << (l), 0x10000 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0x120, 0x40 << (l), 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0x120, 0x4 << (l), 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0x120, 0x400 << (l), 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }

#define APPLE_T6050_CIO_SLPCTRL \
    { T6050_MASK, 2, 0xc, 0x2a, 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    APPLE_T6050_CIO_LANE(0), \
    APPLE_T6050_CIO_LANE(1)

#define APPLE_T6050_CIO_START \
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL }, \
    { T6050_MASK, 38, 0x40, 0x1, 0x1, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL }, \
    { T6050_FIRMWARE, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0xa, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1388, 0, NULL }, \
    { T6050_POLL, 2, 0x260, 0x400, 0x400, 1000000, NULL }, \
    { T6050_MASK, 39, 0x0, 0x10, 0x10, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x64, 0, NULL }

static const struct apple_t6050_usb_step apple_t6050_cio_init_normal[] = {
    APPLE_T6050_CIO_POWERUP,
    APPLE_T6050_CIO_TUNABLES,
    APPLE_T6050_CIO_XBAR(0x0),
    APPLE_T6050_CIO_SLPCTRL,
    APPLE_T6050_CIO_START,
};

static const struct apple_t6050_usb_step apple_t6050_cio_init_reverse[] = {
    APPLE_T6050_CIO_POWERUP,
    APPLE_T6050_CIO_TUNABLES,
    APPLE_T6050_CIO_XBAR(0x1),
    APPLE_T6050_CIO_SLPCTRL,
    APPLE_T6050_CIO_START,
};

#define APPLE_T6050_CIO_TX_DOWN(l) \
    { T6050_MASK, 2, 0x120, 0x100 << (l), 0x100 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0x120, 0x1 << (l), 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0x120, 0x10 << (l), 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }

#define APPLE_T6050_CIO_RX_DOWN(l) \
    { T6050_MASK, 2, 0xc, 0x4000 << (l), 0x4000 << (l), 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0xc, 0x40 << (l), 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0xc, 0x400 << (l), 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0x10, 0x1 << (l), 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }, \
    { T6050_MASK, 2, 0x10, 0x10 << (l), 0x0, 0, NULL }, \
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL }

static const struct apple_t6050_usb_step apple_t6050_cio_shutdown[] = {
    APPLE_T6050_CIO_TX_DOWN(0),
    APPLE_T6050_CIO_TX_DOWN(1),
    { T6050_MASK, 5, 0x0, 0x2, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x10, 0x10, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x1, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 2, 0xc, 0x4, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    APPLE_T6050_CIO_RX_DOWN(0),
    APPLE_T6050_CIO_RX_DOWN(1),
    { T6050_DELAY, 0, 0x0, 0x0, 0xc8, 0, NULL },
    { T6050_FIRMWARE, 0, 0x0, 0x0, 0x0, 0, NULL },
    { T6050_POWER, 0, 0x0, 0x0, 0x0, 0, NULL },
    { T6050_MASK, 39, 0x2c, 0x1, 0x1, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x100, 0x100, 1000, NULL },
    { T6050_MASK, 39, 0x0, 0x10, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x8, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x4, 0x4, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x2, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x2, 0x0, 1000, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x0, 0x1, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_POLL, 39, 0x4, 0x1, 0x0, 1000, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
    { T6050_MASK, 39, 0x8, 0x1, 0x0, 0, NULL },
    { T6050_DELAY, 0, 0x0, 0x0, 0x1, 0, NULL },
};

#endif /* APPLE_TYPEC_T6050_PHY_H */
