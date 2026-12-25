/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_NCO_CORE_H
#define NTASI_APPLE_NCO_CORE_H

/*
 * Apple NCO (Numerically Controlled Oscillator) audio-clock contract,
 * host-testable seam.
 *
 * Ported from the GPL-2.0-or-MIT Linux driver drivers/clk/clk-apple-nco.c at
 * Asahi linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd.  Only register
 * numbers and the rate arithmetic are reproduced -- see LICENSES.md.
 *
 * T6020: nco @ 0x28e03c000 + 0x14000 (t602x-die0.dtsi:9-14), channel stride
 * 0x4000 -> 5 channels.  MCA consumes channels 0..3 (one per cluster).
 * Reference clock nco_clkref = 1 068 000 000 Hz on J314/J414
 * (t600x-j314-j316.dtsi:350-352).
 *
 * ==========================================================================
 * WHY THIS FILE IS SEPARATELY TESTED
 * ==========================================================================
 * REG_DIV's COARSE field is NOT a divisor.  It is a state of an 11-bit Galois
 * LFSR, because the hardware counts input cycles with an LFSR rather than a
 * binary counter.  Writing `div / 4` into COARSE produces a wrong, arbitrary
 * output rate that looks plausible and is very hard to debug from the audio
 * end.  The forward/inverse tables must be generated exactly as
 * applnco_compute_tables() does.
 *
 * No MMIO, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- geometry, clk-apple-nco.c:20-21 ------------------------------------ */

#define NTASI_NCO_CHANNEL_STRIDE  0x4000u
#define NTASI_NCO_CHANNEL_REGSIZE 20u

#define NTASI_NCO_T6020_WINDOW    0x14000u
#define NTASI_NCO_T6020_CHANNELS  5u
/* nco_clkref on J314/J416/J414 */
#define NTASI_NCO_J414S_REF_HZ    1068000000u
/* nco_clkref on T8103 / J313 (linux/arch/arm64/boot/dts/apple/t8103.dtsi) */
#define NTASI_NCO_T8103_REF_HZ    900000000u

/* -- per-channel registers, clk-apple-nco.c:23-29 ---------------------- */

#define NTASI_NCO_REG_CTRL       0x00u
#define NTASI_NCO_CTRL_ENABLE    0x80000000u /* BIT(31) */
#define NTASI_NCO_REG_DIV        0x04u
#define NTASI_NCO_DIV_FINE_MASK   0x00000003u /* GENMASK(1, 0) */
#define NTASI_NCO_DIV_COARSE_MASK 0x00001FFCu /* GENMASK(12, 2) */
#define NTASI_NCO_DIV_COARSE_SHIFT 2u
#define NTASI_NCO_REG_INC1       0x08u
#define NTASI_NCO_REG_INC2       0x0Cu
#define NTASI_NCO_REG_ACCINIT    0x10u

/* clk-apple-nco.c:184: "Presumably a neutral initial value for accumulator" */
#define NTASI_NCO_ACCINIT_VALUE  0x80000000u

/* -- LFSR parameters, clk-apple-nco.c:54-61 ---------------------------- */

#define NTASI_NCO_LFSR_POLY        0xa01u
#define NTASI_NCO_LFSR_INIT        0x7ffu
#define NTASI_NCO_LFSR_LEN         11u
#define NTASI_NCO_LFSR_PERIOD      ((1u << NTASI_NCO_LFSR_LEN) - 1u) /* 2047 */
#define NTASI_NCO_LFSR_TBLSIZE     (1u << NTASI_NCO_LFSR_LEN)        /* 2048 */
#define NTASI_NCO_COARSE_DIV_OFFSET 2u

struct ntasi_nco_tables {
    uint16_t fwd[NTASI_NCO_LFSR_TBLSIZE];
    uint16_t inv[NTASI_NCO_LFSR_TBLSIZE];
};

enum ntasi_nco_status {
    NTASI_NCO_OK = 0,
    NTASI_NCO_ERR_ARGUMENT = -1,
    NTASI_NCO_ERR_RANGE = -2,   /* coarse divisor outside [2, 2 + 2048) */
    NTASI_NCO_ERR_RATE = -3,    /* zero or impossible rate */
    NTASI_NCO_ERR_DECODE = -4,  /* register value cannot be a valid rate */
};

/* Byte offset of NCO channel `ch` within the NCO window. */
uint32_t ntasi_nco_channel_offset(uint32_t ch);

/*
 * Build the Galois LFSR forward/inverse tables, exactly as
 * applnco_compute_tables() (clk-apple-nco.c:101-122):
 *
 *   state = LFSR_INIT;
 *   for (i = LFSR_PERIOD; i > 0; i--) {
 *       state = (state & 1) ? ((state >> 1) ^ (LFSR_POLY >> 1)) : (state >> 1);
 *       fwd[i] = state; inv[state] = i;
 *   }
 *   fwd[0] = 0; inv[0] = 0;    -- zero is special-cased
 */
void ntasi_nco_compute_tables(struct ntasi_nco_tables *tbl);

/* True iff `div / 4` is outside the representable coarse range
 * (clk-apple-nco.c:125-131). */
bool ntasi_nco_div_out_of_range(uint32_t div);

/* Encode a raw divisor into a REG_DIV value (clk-apple-nco.c:133-142). */
int ntasi_nco_div_translate(const struct ntasi_nco_tables *tbl, uint32_t div,
                            uint32_t *out);

/* Decode a REG_DIV value back to the raw divisor
 * (clk-apple-nco.c:144-153). */
int ntasi_nco_div_translate_inv(const struct ntasi_nco_tables *tbl, uint32_t regval,
                                uint32_t *out);

struct ntasi_nco_rate_regs {
    uint32_t div;     /* REG_DIV, LFSR-encoded */
    uint32_t inc1;    /* REG_INC1 */
    uint32_t inc2;    /* REG_INC2 (wraps negative; that is intended) */
    uint32_t accinit; /* REG_ACCINIT */
    uint32_t raw_div; /* the pre-encoding divisor, for diagnostics */
};

/*
 * Compute the register set for a target rate (applnco_set_rate,
 * clk-apple-nco.c:153-186):
 *
 *   div  = 2 * parent_rate / rate;
 *   inc1 = 2 * parent_rate - div * rate;
 *   inc2 = inc1 - rate;
 *
 * Additionally validates the condition applnco_recalc_rate() requires for the
 * result to be decodable (clk-apple-nco.c:200-202): inc1 < 2^31,
 * inc2 >= 2^31, and not both increments zero.  Linux does not check this on
 * the write path; we do, because a set of registers whose rate cannot be read
 * back is a set that will not produce the requested clock.
 *
 * The caller must disable CTRL_ENABLE before writing DIV/INC and restore it
 * afterwards (clk-apple-nco.c:171-182).
 */
int ntasi_nco_compute_rate_regs(const struct ntasi_nco_tables *tbl, uint64_t parent_rate,
                                uint64_t rate, struct ntasi_nco_rate_regs *out);

/*
 * Recover the actual output rate from a register set (applnco_recalc_rate,
 * clk-apple-nco.c:190-212):
 *
 *   incbase = inc1 - inc2;
 *   rate = parent_rate * 2 * incbase / (div * incbase + inc1);
 *
 * Returns NTASI_NCO_ERR_DECODE for the unsupported cases Linux returns 0 for.
 */
int ntasi_nco_recalc_rate(const struct ntasi_nco_tables *tbl, uint64_t parent_rate,
                          const struct ntasi_nco_rate_regs *regs, uint64_t *out_rate);

/*
 * Rate limits for a parent clock (applnco_determine_rate,
 * clk-apple-nco.c:215-223):
 *   lo = parent_rate / (COARSE_DIV_OFFSET + LFSR_TBLSIZE) + 1
 *   hi = parent_rate / COARSE_DIV_OFFSET
 */
void ntasi_nco_rate_limits(uint64_t parent_rate, uint64_t *out_lo, uint64_t *out_hi);

#endif /* NTASI_APPLE_NCO_CORE_H */
