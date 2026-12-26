/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_DIRECT_CORE_H
#define ASI_APPLE_DISPLAY_DIRECT_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * J813 (Mac17,3, T8142) internal display: the resource contract of the Mu
 * device ACPI\AURA8180 and the read-only DCP probe that is the first hardware
 * step of the standalone AppleDisplay route (DIRECT-DISPLAY-PLAN.md).
 *
 * Addresses come from the J813 device tree in aurora-silicon/linux e50ba38
 * (t8142-j813-display.dtsi, read from this machine's ADT). The published
 * windows do not overlap: disp-3 contains the ASC (+0x600000), its mailbox
 * (+0x608000) and iop-vbar (+0x50000); disp-4 contains the pmgr bandwidth
 * scratch (+0x20000) and doorbell (+0xa4000). No interrupt is published:
 * Aura routes no DCP line to Windows, so the J813 path polls.
 *
 * Portable: no WDK, no allocation, no MMIO. See
 * tests/DIRECT-PROBE-FAILURE-MODEL.md.
 */
#define ASI_DIRECT_RESOURCE_COUNT 7u

enum asi_dcp_board_id {
    ASI_DCP_BOARD_J813 = 0,
    ASI_DCP_BOARD_J516C = 1,
    ASI_DCP_BOARD_J815 = 2,
    ASI_DCP_BOARD_J313 = 3,
    ASI_DCP_BOARD_J514S = 4,
    ASI_DCP_BOARD_J804 = 5,
    ASI_DCP_BOARD_J713 = 6,
    ASI_DCP_BOARD_J715 = 7,
    ASI_DCP_BOARD_J604 = 8,
    ASI_DCP_BOARD_J614S = 9,
    ASI_DCP_BOARD_J616S = 10,
    ASI_DCP_BOARD_J614C = 11,
    ASI_DCP_BOARD_J616C = 12,
    ASI_DCP_BOARD_J516S = 13,
    ASI_DCP_BOARD_J514C = 14,
    ASI_DCP_BOARD_J514M = 15,
    ASI_DCP_BOARD_J516M = 16,
    ASI_DCP_BOARD_J704 = 17,
};

enum asi_dcp_proto_kind {
    ASI_DCP_PROTO_H17G_26 = 0, /* J813 (T8142, macOS 26.x) */
    ASI_DCP_PROTO_V27_2 = 1,   /* macOS 27.2 (26B123/26B131) */
    ASI_DCP_PROTO_V27_3 = 2,   /* macOS 27.3 (26C60/26C62) */
};

/* Optional session-level protocol override (0 = use board->proto). */
enum asi_dcp_proto_override {
    ASI_DCP_PROTO_OVERRIDE_NONE = 0,
    ASI_DCP_PROTO_OVERRIDE_H17G_26 = 1,
    ASI_DCP_PROTO_OVERRIDE_V27_2 = 2,
    ASI_DCP_PROTO_OVERRIDE_V27_3 = 3,
};

enum asi_direct_role {
    ASI_DIRECT_DISP_0 = 0,
    ASI_DIRECT_DISP_1,
    ASI_DIRECT_DISP0_DART,
    ASI_DIRECT_DCP_DART,
    ASI_DIRECT_DISP_2,
    ASI_DIRECT_DISP_3,
    ASI_DIRECT_DISP_4
};

/* J516c (Mac15,9, T6031) internal display windows (GPUF.asl indices 9..15).
 * Note: _CRS disp-0 is 0x690000 to stay disjoint from disp-1..3 for Windows
 * PnP; D411 physical bypass metadata reports 0x4000000 (live ADT reg[0]). */
#define ASI_J516C_DISP_0_BASE UINT64_C(0x384000000)
#define ASI_J516C_DISP_0_LENGTH UINT64_C(0x690000)
#define ASI_J516C_DISP_0_D411_LENGTH UINT64_C(0x4000000)
#define ASI_J516C_DISP_1_BASE UINT64_C(0x385320000)
#define ASI_J516C_DISP_1_LENGTH UINT64_C(0x4000)
#define ASI_J516C_DISP0_DART_BASE UINT64_C(0x385304000)
#define ASI_J516C_DISP0_DART_LENGTH UINT64_C(0x4000)
#define ASI_J516C_DCP_DART_BASE UINT64_C(0x38530c000)
#define ASI_J516C_DCP_DART_LENGTH UINT64_C(0x4000)
#define ASI_J516C_DISP_2_BASE UINT64_C(0x385344000)
#define ASI_J516C_DISP_2_LENGTH UINT64_C(0x4000)
#define ASI_J516C_DISP_3_BASE UINT64_C(0x386800000)
#define ASI_J516C_DISP_3_LENGTH UINT64_C(0x800000)
#define ASI_J516C_DISP_4_BASE UINT64_C(0x2903d0000)
#define ASI_J516C_DISP_4_LENGTH UINT64_C(0x4000)
#define ASI_J516C_ASC_OFFSET UINT32_C(0x400000)
#define ASI_J516C_MAILBOX_OFFSET UINT32_C(0x408000)
#define ASI_J516C_SCANOUT_SID 0u
#define ASI_J516C_PIODMA_SID 4u
#define ASI_J516C_DCP_SID 5u
#define ASI_J516C_DVA_BASE UINT64_C(0x10000000000)
/* iBoot uses root slots 0..4 on J516c; reserve slots 8..15 (256 MiB). */
#define ASI_J516C_ARENA_BASE UINT64_C(0x10010000000)
#define ASI_J516C_ARENA_LENGTH UINT64_C(0x10000000)
#define ASI_J516C_BW_SCRATCH_BASE UINT64_C(0x2903d1208)
#define ASI_J516C_CLOCK0_HZ UINT64_C(712000000)
#define ASI_J516C_PRIMARY_SLOT 0u
#define ASI_J516C_CURSOR_SLOT 1u
#define ASI_J516C_PANEL_WIDTH 3456u
#define ASI_J516C_PANEL_HEIGHT 2234u
#define ASI_J516C_PANEL_STRIDE 13824u
#define ASI_J516C_PANEL_WIDTH_MM 346u
#define ASI_J516C_PANEL_HEIGHT_MM 223u
#define ASI_J516C_PANEL_MAX_NITS 500u
#define ASI_J516C_PANEL_PEAK_NITS 1600u       /* ADT LmaxProduct = 1600 nits (XDR mini-LED) */
#define ASI_J516C_EDR_CEILING_X1000 16000u    /* ADT EDRPotentialHeadroom = 16.0x */
#define ASI_J516C_PREFERRED_REFRESH_HZ 120u   /* ProMotion 120 Hz */

/* J514s (Mac15,6, T6030) internal display windows (GPUF.asl indices 9..15). */
#define ASI_J514S_DISP_0_BASE UINT64_C(0x28c000000)
#define ASI_J514S_DISP_0_LENGTH UINT64_C(0x690000)
#define ASI_J514S_DISP_0_D411_LENGTH UINT64_C(0x4000000)
#define ASI_J514S_DISP_1_BASE UINT64_C(0x28d320000)
#define ASI_J514S_DISP_1_LENGTH UINT64_C(0x4000)
#define ASI_J514S_DISP0_DART_BASE UINT64_C(0x28d304000)
#define ASI_J514S_DISP0_DART_LENGTH UINT64_C(0x4000)
#define ASI_J514S_DCP_DART_BASE UINT64_C(0x28d30c000)
#define ASI_J514S_DCP_DART_LENGTH UINT64_C(0x4000)
#define ASI_J514S_DISP_2_BASE UINT64_C(0x28d344000)
#define ASI_J514S_DISP_2_LENGTH UINT64_C(0x4000)
#define ASI_J514S_DISP_3_BASE UINT64_C(0x28e800000)
#define ASI_J514S_DISP_3_LENGTH UINT64_C(0x800000)
#define ASI_J514S_DISP_4_BASE UINT64_C(0x3503d0000)
#define ASI_J514S_DISP_4_LENGTH UINT64_C(0x4000)
#define ASI_J514S_ASC_OFFSET UINT32_C(0x400000)
#define ASI_J514S_MAILBOX_OFFSET UINT32_C(0x408000)
#define ASI_J514S_SCANOUT_SID 0u
#define ASI_J514S_PIODMA_SID 4u
#define ASI_J514S_DCP_SID 5u
#define ASI_J514S_DVA_BASE UINT64_C(0x10000000000)
#define ASI_J514S_ARENA_BASE UINT64_C(0x10010000000)
#define ASI_J514S_ARENA_LENGTH UINT64_C(0x10000000)
/* PTD SOC-DEV-BWR[1] entry 305 in disp-4 (0x3503d0000 + 0x988), verified
 * against live J514s ADT iop-pmp-nub ptd-range and Linux t6030-dcp.dtsi. */
#define ASI_J514S_BW_SCRATCH_BASE UINT64_C(0x3503d0988)
#define ASI_J514S_CLOCK0_HZ UINT64_C(712000000)
#define ASI_J514S_PRIMARY_SLOT 0u
#define ASI_J514S_CURSOR_SLOT 1u
#define ASI_J514S_PANEL_WIDTH 3024u
#define ASI_J514S_PANEL_HEIGHT 1964u
#define ASI_J514S_PANEL_STRIDE 12096u
#define ASI_J514S_PANEL_WIDTH_MM 302u
#define ASI_J514S_PANEL_HEIGHT_MM 196u
#define ASI_J514S_PANEL_MAX_NITS 500u
#define ASI_J514S_PANEL_PEAK_NITS 1600u
#define ASI_J514S_EDR_CEILING_X1000 16000u
#define ASI_J514S_PREFERRED_REFRESH_HZ 120u

/* J313 (MacBookAir10,1, T8103 / Apple M1, macOS 27.2.1 26B131) internal display
 * windows (live 27.2 ADT t8103-j313.txt, Linux t8103.dtsi, GPUF.asl 9..15).
 * T8020 DART uses a 32-bit DVA space [0x0, 0xfc000000) (126 L1 slots of 32 MiB
 * in TTBR[0]). iBoot maps low DVAs and Aura uses [0x10000000, 0x20000000);
 * reserve 256 MiB at [0xc0000000, 0xd0000000) (root slots 96..103). */
#define ASI_J313_DISP_0_BASE UINT64_C(0x230000000)
#define ASI_J313_DISP_0_LENGTH UINT64_C(0x3e8000)
#define ASI_J313_DISP_1_BASE UINT64_C(0x231320000)
#define ASI_J313_DISP_1_LENGTH UINT64_C(0x4000)
#define ASI_J313_DISP0_DART_BASE UINT64_C(0x231304000)
#define ASI_J313_DISP0_DART_LENGTH UINT64_C(0x4000)
#define ASI_J313_DCP_DART_BASE UINT64_C(0x23130c000)
#define ASI_J313_DCP_DART_LENGTH UINT64_C(0x4000)
#define ASI_J313_DISP_2_BASE UINT64_C(0x231344000)
#define ASI_J313_DISP_2_LENGTH UINT64_C(0x4000)
#define ASI_J313_DISP_3_BASE UINT64_C(0x231800000)
#define ASI_J313_DISP_3_LENGTH UINT64_C(0x800000)
#define ASI_J313_DISP_4_BASE UINT64_C(0x23b3d0000)
#define ASI_J313_DISP_4_LENGTH UINT64_C(0x4000)
#define ASI_J313_BW_SCRATCH_REG_BASE UINT64_C(0x23b738000)
#define ASI_J313_BW_SCRATCH_REG_LENGTH UINT64_C(0x1000)
#define ASI_J313_BW_SCRATCH_BASE UINT64_C(0x23b738014)
#define ASI_J313_BW_DOORBELL_REG_BASE UINT64_C(0x23bc3c000)
#define ASI_J313_BW_DOORBELL_REG_LENGTH UINT64_C(0x1000)
#define ASI_J313_ASC_OFFSET UINT32_C(0x400000)
#define ASI_J313_MAILBOX_OFFSET UINT32_C(0x408000)
#define ASI_J313_SCANOUT_SID 0u
#define ASI_J313_PIODMA_SID 4u
#define ASI_J313_DCP_SID 0u
#define ASI_J313_DVA_BASE UINT64_C(0x0)
#define ASI_J313_DVA_LIMIT UINT64_C(0xfc000000)
#define ASI_J313_ARENA_BASE UINT64_C(0xc0000000)
#define ASI_J313_ARENA_LENGTH UINT64_C(0x10000000)
#define ASI_J313_CLOCK0_HZ UINT64_C(533333328)
#define ASI_J313_PRIMARY_SLOT 0u
#define ASI_J313_CURSOR_SLOT 1u
#define ASI_J313_PANEL_WIDTH 2560u
#define ASI_J313_PANEL_HEIGHT 1600u
#define ASI_J313_PANEL_STRIDE 10240u
#define ASI_J313_PANEL_WIDTH_MM 286u
#define ASI_J313_PANEL_HEIGHT_MM 179u
#define ASI_J313_PANEL_MAX_NITS 420u
#define ASI_J313_PANEL_PEAK_NITS 420u
#define ASI_J313_EDR_CEILING_X1000 1000u
#define ASI_J313_PREFERRED_REFRESH_HZ 60u

#define ASI_J813_DISP_0_BASE UINT64_C(0x284000000)
#define ASI_J813_DISP_0_LENGTH UINT64_C(0xb1c000)
#define ASI_J813_DISP_1_BASE UINT64_C(0x286240000)
#define ASI_J813_DISP_1_LENGTH UINT64_C(0x10000)
#define ASI_J813_DISP0_DART_BASE UINT64_C(0x286300000)
#define ASI_J813_DISP0_DART_LENGTH UINT64_C(0xc000)
#define ASI_J813_DCP_DART_BASE UINT64_C(0x286340000)
#define ASI_J813_DCP_DART_LENGTH UINT64_C(0x20000)
#define ASI_J813_DISP_2_BASE UINT64_C(0x2863ac000)
#define ASI_J813_DISP_2_LENGTH UINT64_C(0x4000)
#define ASI_J813_DISP_3_BASE UINT64_C(0x286800000)
#define ASI_J813_DISP_3_LENGTH UINT64_C(0x800000)
#define ASI_J813_DISP_4_BASE UINT64_C(0x382700000)
#define ASI_J813_DISP_4_LENGTH UINT64_C(0x114000)

/* Offsets inside disp-3. */
#define ASI_J813_ASC_OFFSET UINT32_C(0x600000)
#define ASI_J813_MAILBOX_OFFSET UINT32_C(0x608000)
#define ASI_J813_ASC_CPU_CONTROL (ASI_J813_ASC_OFFSET + 0x44u)
#define ASI_J813_ASC_CPU_STATUS (ASI_J813_ASC_OFFSET + 0x48u)
#define ASI_J813_ASC_CPU_CONTROL_RUN UINT32_C(0x10)
#define ASI_J813_MBOX_A2I_CONTROL (ASI_J813_MAILBOX_OFFSET + 0x110u)
#define ASI_J813_MBOX_I2A_CONTROL (ASI_J813_MAILBOX_OFFSET + 0x114u)

/* DART streams (t8142-j813-display.dtsi) and the DVA window both use. */
#define ASI_J813_SCANOUT_SID 0u
#define ASI_J813_PIODMA_SID 16u
#define ASI_J813_DCP_SID 23u
#define ASI_J813_DVA_BASE UINT64_C(0x10000000000)

/* Our DART arena in streams 23 and 0 (DIRECT-DCP-ADOPTION.md): root slots
 * 4..11 of the single T8110 root, i.e. the 256 MiB after the 128 MiB that
 * iBoot uses (boot-56 probe). One root slot spans 32 MiB. */
#define ASI_J813_ARENA_BASE UINT64_C(0x10008000000)
#define ASI_J813_ARENA_LENGTH UINT64_C(0x10000000)
/* J815 (15" panel, 2880x1864): iBoot's DCP stream maps up to 0x10008224000
 * (crash log at 0x100081fc000 + 0x20000, then 0x1000821c000 + 0x8000), so
 * root slot 4 is busy and J813's arena cannot be adopted. Reserve slots
 * 8..15 instead, as on J516c; every iBoot mapping of the DCP, PIODMA and
 * scanout streams ends below slot 5 on J815. */
#define ASI_J815_ARENA_BASE UINT64_C(0x10010000000)
#define ASI_J815_ARENA_LENGTH UINT64_C(0x10000000)

/* J704 (MacBook Pro 14", T8142 / Apple M5): shares T8142 display MMIO windows
 * with J813/J815, uses the higher arena slots like J815, and drives a 14"
 * 3024x1964 XDR ProMotion 120 Hz panel (1000 nits SDR / 1600 nits peak). */
#define ASI_J704_PANEL_WIDTH 3024u
#define ASI_J704_PANEL_HEIGHT 1964u
#define ASI_J704_PANEL_STRIDE 12096u
#define ASI_J704_PANEL_WIDTH_MM 302u
#define ASI_J704_PANEL_HEIGHT_MM 196u
#define ASI_J704_PANEL_MAX_NITS 1000u
#define ASI_J704_PANEL_PEAK_NITS 1600u
#define ASI_J704_EDR_CEILING_X1000 16000u
#define ASI_J704_PREFERRED_REFRESH_HZ 120u

/* J804 (MacBook Pro 14", T8152 / Apple M6, macOS 27.2) internal display
 * windows (live 27.2 ADT t8152-j804.txt, GPUF.asl indices 9..15).
 * Gen3 DART (dart,gen3) with external 128-bit TLBI aperture (routed via EL2
 * HVC) and ASCWrap v8 external post-office mailbox #5 at 0x316020500+0x80. */
#define ASI_J804_DISP_0_BASE UINT64_C(0x284000000)
#define ASI_J804_DISP_0_LENGTH UINT64_C(0xd14000)
#define ASI_J804_DISP_1_BASE UINT64_C(0x286240000)
#define ASI_J804_DISP_1_LENGTH UINT64_C(0x10000)
#define ASI_J804_DISP0_DART_BASE UINT64_C(0x286300000)
#define ASI_J804_DISP0_DART_LENGTH UINT64_C(0xc000)
#define ASI_J804_DCP_DART_BASE UINT64_C(0x286340000)
#define ASI_J804_DCP_DART_LENGTH UINT64_C(0x20000)
#define ASI_J804_DISP_2_BASE UINT64_C(0x2863ac000)
#define ASI_J804_DISP_2_LENGTH UINT64_C(0x4000)
#define ASI_J804_DISP_3_BASE UINT64_C(0x286800000)
#define ASI_J804_DISP_3_LENGTH UINT64_C(0x7f4000)
#define ASI_J804_DISP_4_BASE UINT64_C(0x302800000)
#define ASI_J804_DISP_4_LENGTH UINT64_C(0x1d4000)
#define ASI_J804_ASC_OFFSET UINT32_C(0x600000)
#define ASI_J804_POSTOFFICE_MBOX_BASE UINT64_C(0x316020500)
#define ASI_J804_POSTOFFICE_MBOX_LENGTH UINT32_C(0x80)
#define ASI_J804_SCANOUT_SID 0u
#define ASI_J804_PIODMA_SID 16u
#define ASI_J804_DCP_SID 23u
#define ASI_J804_DVA_BASE UINT64_C(0x10000000000)
#define ASI_J804_ARENA_BASE UINT64_C(0x10010000000)
#define ASI_J804_ARENA_LENGTH UINT64_C(0x10000000)
#define ASI_J804_PANEL_WIDTH 3024u
#define ASI_J804_PANEL_HEIGHT 1964u
#define ASI_J804_PANEL_STRIDE 12096u
#define ASI_J804_PANEL_WIDTH_MM 302u
#define ASI_J804_PANEL_HEIGHT_MM 196u
#define ASI_J804_PANEL_MAX_NITS 600u
#define ASI_J804_PANEL_PEAK_NITS 1600u
#define ASI_J804_EDR_CEILING_X1000 16000u
#define ASI_J804_PREFERRED_REFRESH_HZ 120u
#define ASI_J804_DISP_TLBI_HVC_CALL UINT64_C(0x445350544c420001) /* "DSPTLB\0\1" */
#define ASI_J804_DISP_TLBI_HVC_ACK  UINT64_C(0x445350544c420002) /* "DSPTLB\0\2" */

/* T8132 (Apple M4: J713 MBA 13", J715 MBA 15", J604 MBP 14") internal display
 * windows (live 27.2 t8132-j713.txt ADT & Linux t8132-dcp.dtsi). */
#define ASI_T8132_DISP_0_BASE UINT64_C(0x308000000)
#define ASI_T8132_DISP_0_LENGTH UINT64_C(0xc20000)
#define ASI_T8132_DISP_1_BASE UINT64_C(0x30a240000)
#define ASI_T8132_DISP_1_LENGTH UINT64_C(0x10000)
#define ASI_T8132_DISP0_DART_BASE UINT64_C(0x30a300000)
#define ASI_T8132_DISP0_DART_LENGTH UINT64_C(0xc000)
#define ASI_T8132_DCP_DART_BASE UINT64_C(0x30a340000)
#define ASI_T8132_DCP_DART_LENGTH UINT64_C(0x20000)
#define ASI_T8132_DISP_2_BASE UINT64_C(0x30a3a8000)
#define ASI_T8132_DISP_2_LENGTH UINT64_C(0x4000)
#define ASI_T8132_DISP_3_BASE UINT64_C(0x30a800000)
#define ASI_T8132_DISP_3_LENGTH UINT64_C(0x800000)
#define ASI_T8132_DISP_4_BASE UINT64_C(0x382800000)
#define ASI_T8132_DISP_4_LENGTH UINT64_C(0xbc000)
#define ASI_T8132_ASC_OFFSET UINT32_C(0x600000)
#define ASI_T8132_MAILBOX_OFFSET UINT32_C(0x608000)
#define ASI_T8132_SCANOUT_SID 0u
#define ASI_T8132_PIODMA_SID 16u
#define ASI_T8132_DCP_SID 23u
#define ASI_T8132_DVA_BASE UINT64_C(0x10000000000)
#define ASI_T8132_ARENA_BASE UINT64_C(0x10010000000)
#define ASI_T8132_ARENA_LENGTH UINT64_C(0x10000000)
#define ASI_T8132_CLOCK0_HZ UINT64_C(24000000)
#define ASI_T8132_PRIMARY_SLOT 2u
#define ASI_T8132_CURSOR_SLOT 3u

#define ASI_J713_PANEL_WIDTH 2560u
#define ASI_J713_PANEL_HEIGHT 1664u
#define ASI_J713_PANEL_STRIDE 10240u
#define ASI_J713_PANEL_WIDTH_MM 290u
#define ASI_J713_PANEL_HEIGHT_MM 188u
#define ASI_J713_PANEL_MAX_NITS 500u
#define ASI_J713_PANEL_PEAK_NITS 500u
#define ASI_J713_EDR_CEILING_X1000 1000u
#define ASI_J713_PREFERRED_REFRESH_HZ 60u

#define ASI_J715_PANEL_WIDTH 2880u
#define ASI_J715_PANEL_HEIGHT 1864u
#define ASI_J715_PANEL_STRIDE 11520u
#define ASI_J715_PANEL_WIDTH_MM 327u
#define ASI_J715_PANEL_HEIGHT_MM 211u
#define ASI_J715_PANEL_MAX_NITS 500u
#define ASI_J715_PANEL_PEAK_NITS 500u
#define ASI_J715_EDR_CEILING_X1000 1000u
#define ASI_J715_PREFERRED_REFRESH_HZ 60u

#define ASI_J604_PANEL_WIDTH 3024u
#define ASI_J604_PANEL_HEIGHT 1964u
#define ASI_J604_PANEL_STRIDE 12096u
#define ASI_J604_PANEL_WIDTH_MM 302u
#define ASI_J604_PANEL_HEIGHT_MM 196u
#define ASI_J604_PANEL_MAX_NITS 1000u
#define ASI_J604_PANEL_PEAK_NITS 1600u
#define ASI_J604_EDR_CEILING_X1000 16000u
#define ASI_J604_PREFERRED_REFRESH_HZ 120u

/* T6040 / T6041 (Apple M4 Pro / M4 Max: J614s, J616s, J614c, J616c) internal
 * display windows (live 26.6.2 t6040-j616s.txt & t6041-j616c.txt ADTs, Linux
 * t604x.dtsi). _CRS disp-0 is clamped to 0x2240000 by Mu AuraGenericGpuDevice
 * to stay disjoint from disp-1 (0x402240000); D411 physical metadata carries
 * the full ADT reg[0] span 0x4000000. */
#define ASI_T604X_DISP_0_BASE UINT64_C(0x400000000)
#define ASI_T604X_DISP_0_LENGTH UINT64_C(0x2240000)
#define ASI_T604X_DISP_0_D411_LENGTH UINT64_C(0x4000000)
#define ASI_T604X_DISP_1_BASE UINT64_C(0x402240000)
#define ASI_T604X_DISP_1_LENGTH UINT64_C(0x10000)
#define ASI_T604X_DISP0_DART_BASE UINT64_C(0x402300000)
#define ASI_T604X_DISP0_DART_LENGTH UINT64_C(0xc000)
#define ASI_T604X_DCP_DART_BASE UINT64_C(0x402340000)
#define ASI_T604X_DCP_DART_LENGTH UINT64_C(0x20000)
#define ASI_T604X_DISP_2_BASE UINT64_C(0x4023a8000)
#define ASI_T604X_DISP_2_LENGTH UINT64_C(0x4000)
#define ASI_T604X_DISP_3_BASE UINT64_C(0x402800000)
#define ASI_T604X_DISP_3_LENGTH UINT64_C(0x800000)
#define ASI_T604X_DISP_4_BASE UINT64_C(0x504800000)
#define ASI_T604X_DISP_4_LENGTH UINT64_C(0xbc000)
#define ASI_T604X_ASC_OFFSET UINT32_C(0x600000)
#define ASI_T604X_MAILBOX_OFFSET UINT32_C(0x608000)
#define ASI_T604X_SCANOUT_SID 0u
#define ASI_T604X_PIODMA_SID 16u
#define ASI_T604X_DCP_SID 23u
#define ASI_T604X_DVA_BASE UINT64_C(0x10000000000)
#define ASI_T604X_ARENA_BASE UINT64_C(0x10010000000)
#define ASI_T604X_ARENA_LENGTH UINT64_C(0x10000000)
#define ASI_T604X_BW_SCRATCH_BASE UINT64_C(0x504820000)
#define ASI_T604X_CLOCK0_HZ UINT64_C(712000000)
#define ASI_T604X_PRIMARY_SLOT 2u
#define ASI_T604X_CURSOR_SLOT 3u

#define ASI_J614_PANEL_WIDTH 3024u
#define ASI_J614_PANEL_HEIGHT 1964u
#define ASI_J614_PANEL_STRIDE 12096u
#define ASI_J614_PANEL_WIDTH_MM 302u
#define ASI_J614_PANEL_HEIGHT_MM 196u
#define ASI_J614_PANEL_MAX_NITS 600u
#define ASI_J614_PANEL_PEAK_NITS 1600u
#define ASI_J614_EDR_CEILING_X1000 16000u
#define ASI_J614_PREFERRED_REFRESH_HZ 120u

#define ASI_J616_PANEL_WIDTH 3456u
#define ASI_J616_PANEL_HEIGHT 2234u
#define ASI_J616_PANEL_STRIDE 13824u
#define ASI_J616S_PANEL_WIDTH_MM 345u
#define ASI_J616C_PANEL_WIDTH_MM 346u
#define ASI_J616_PANEL_HEIGHT_MM 223u
#define ASI_J616_PANEL_MAX_NITS 600u
#define ASI_J616_PANEL_PEAK_NITS 1600u
#define ASI_J616_EDR_CEILING_X1000 16000u
#define ASI_J616_PREFERRED_REFRESH_HZ 120u
#define ASI_DIRECT_ROOT_SLOT_SPAN UINT64_C(0x2000000)
#define ASI_DIRECT_ROOT_ENTRIES 2048u

/* One-shot arm value (REG_DWORD in the driver key's Parameters) and record. */
#define ASI_DIRECT_PROBE_ARM UINT32_C(0x44313350) /* 'D13P' */
#define ASI_DIRECT_PROBE_MAGIC UINT32_C(0x5044384a) /* "J8DP" */
#define ASI_DIRECT_PROBE_VERSION 1u
#define ASI_DIRECT_PROBE_STREAMS 3u
#define ASI_DIRECT_PROBE_MAX_RUNS 96u
/* Smallest run accepted as the inherited scanout surface. */
#define ASI_DIRECT_PROBE_FB_MIN_LENGTH UINT64_C(0x800000)
#define ASI_DIRECT_PROBE_HEADER_SIZE 0xf0u
#define ASI_DIRECT_PROBE_RUN_SIZE 0x20u
#define ASI_DIRECT_PROBE_RECORD_MAX \
    (ASI_DIRECT_PROBE_HEADER_SIZE + \
     ASI_DIRECT_PROBE_MAX_RUNS * ASI_DIRECT_PROBE_RUN_SIZE)

enum asi_direct_status {
    ASI_DIRECT_OK = 0,
    ASI_DIRECT_ERR_ARGUMENT = -300,
    ASI_DIRECT_ERR_COUNT = -301,
    ASI_DIRECT_ERR_MEMORY = -302,
    ASI_DIRECT_ERR_INTERRUPT = -303,
    ASI_DIRECT_ERR_IO = -304,
    ASI_DIRECT_ERR_MAP = -305,
    ASI_DIRECT_ERR_WIRE = -306,
    ASI_DIRECT_ERR_UNSUPPORTED = -307,
    ASI_DIRECT_ERR_NOT_FOUND = -308,
    ASI_DIRECT_ERR_AMBIGUOUS = -309,
    ASI_DIRECT_ERR_INCOMPLETE = -310,
    ASI_DIRECT_ERR_SIZE = -311,
    /* A page table itself lies in OS RAM: never mapped (a second cache
     * attribute on OS RAM can bugcheck), and adoption must be refused. */
    ASI_DIRECT_ERR_TABLE_IN_OS_RAM = -312
};

struct asi_direct_range {
    uint64_t start;
    uint64_t length;
};

struct asi_dcp_board_config {
    uint32_t board_id; /* enum asi_dcp_board_id */
    uint32_t proto;    /* enum asi_dcp_proto_kind */
    struct asi_direct_range windows[ASI_DIRECT_RESOURCE_COUNT];
    uint32_t asc_offset;
    uint32_t mailbox_offset;
    uint8_t sid_dcp;
    uint8_t sid_piodma;
    uint8_t sid_scanout;
    uint8_t require_range_inv;
    uint64_t dva_base;
    uint64_t arena_base;
    uint64_t arena_length;
    struct asi_direct_range d411_regs[7];
    uint32_t d411_reg_count;
    uint64_t bw_scratch_addr;
    uint64_t bw_doorbell_addr;
    uint64_t clocks_hz[2];
    uint32_t clock_count;
    uint32_t primary_slot;
    uint32_t cursor_slot;
    uint32_t panel_width;
    uint32_t panel_height;
    uint32_t panel_stride;
    uint32_t panel_width_mm;
    uint32_t panel_height_mm;
    uint32_t panel_max_nits;
    uint32_t panel_peak_nits;
    uint32_t edr_ceiling_x1000;
    uint32_t preferred_refresh_hz;
    uint64_t crashlog_iova;
    uint32_t crashlog_size;
    uint8_t dart_t8020; /* 0 = T8110/T6031 DART, 1 = T8020 (T8103) DART */
    uint8_t dart_gen3;  /* 1 = Gen3 DART (T8152): 37:10 PTEs + EL2 TLBI HVC */
    uint8_t asc_v8_postoffice; /* 1 = ASCWrap v8 external post-office mailbox */
    uint64_t postoffice_mbox_pa;
    uint32_t postoffice_mbox_length;
};

extern const struct asi_dcp_board_config asi_dcp_board_j813;
extern const struct asi_dcp_board_config asi_dcp_board_j815;
extern const struct asi_dcp_board_config asi_dcp_board_j516c;
extern const struct asi_dcp_board_config asi_dcp_board_j514s;
extern const struct asi_dcp_board_config asi_dcp_board_j313;
extern const struct asi_dcp_board_config asi_dcp_board_j804;
extern const struct asi_dcp_board_config asi_dcp_board_j713;
extern const struct asi_dcp_board_config asi_dcp_board_j715;
extern const struct asi_dcp_board_config asi_dcp_board_j604;
extern const struct asi_dcp_board_config asi_dcp_board_j614s;
extern const struct asi_dcp_board_config asi_dcp_board_j616s;
extern const struct asi_dcp_board_config asi_dcp_board_j614c;
extern const struct asi_dcp_board_config asi_dcp_board_j616c;
extern const struct asi_dcp_board_config asi_dcp_board_j516s;
extern const struct asi_dcp_board_config asi_dcp_board_j514c;
extern const struct asi_dcp_board_config asi_dcp_board_j514m;
extern const struct asi_dcp_board_config asi_dcp_board_j516m;
extern const struct asi_dcp_board_config asi_dcp_board_j704;

const struct asi_dcp_board_config *asi_dcp_board_lookup(uint32_t board_id);
const struct asi_dcp_board_config *asi_dcp_board_lookup_by_target_type(
    const char *target_type,
    const struct asi_dcp_board_config *window_family);
const struct asi_dcp_board_config *asi_dcp_board_detect_from_windows(
    const struct asi_direct_range *memory, size_t memory_count);
const struct asi_dcp_board_config *asi_dcp_board_refine_from_fb_length(
    const struct asi_dcp_board_config *board, uint64_t fb_length);

/* Exactly the seven windows (any order, no duplicates) and no interrupt.
 * On success out[] is normalized by role. */
int asi_direct_resources_validate(const struct asi_direct_range *memory,
                                size_t memory_count, size_t interrupt_count,
                                struct asi_direct_range out[ASI_DIRECT_RESOURCE_COUNT]);
int asi_direct_resources_validate_ex(const struct asi_dcp_board_config *board,
                                   const struct asi_direct_range *memory,
                                   size_t memory_count, size_t interrupt_count,
                                   struct asi_direct_range out[ASI_DIRECT_RESOURCE_COUNT]);

/* The only registers the probe may read. A platform read32 should refuse
 * anything else as a second, independent guard. */
bool asi_direct_probe_offset_allowed(enum asi_direct_role role, uint32_t offset);
bool asi_direct_probe_offset_allowed_ex(const struct asi_dcp_board_config *board,
                                      enum asi_direct_role role, uint32_t offset);

struct asi_direct_probe_io {
    void *context;
    int (*read32)(void *context, enum asi_direct_role role, uint32_t offset,
                  uint32_t *value);
    /* Map one 16-KiB table page read-only; 2048 little-endian entries. */
    int (*map_table)(void *context, uint64_t physical_address,
                     const uint64_t **cpu_address);
    void (*unmap_table)(void *context, const uint64_t *cpu_address,
                        uint64_t physical_address);
    /* 1 if [pa, pa+length) intersects memory the OS manages, 0 if not,
     * negative on error. */
    int (*os_ram_overlaps)(void *context, uint64_t physical_address,
                           uint64_t length);
};

struct asi_direct_probe_stream {
    uint8_t dart_role;      /* ASI_DIRECT_DISP0_DART or ASI_DIRECT_DCP_DART */
    uint8_t sid;
    uint8_t pa_width;
    uint8_t walked;
    int32_t attach_status;  /* ntasi_dart_t8110_handoff_attach() result */
    uint32_t tcr;
    uint32_t ttbr;
    uint64_t root_physical;
    int32_t walk_status;
    uint32_t run_count;     /* total, including runs not recorded */
    uint64_t mapped_bytes;
    uint32_t os_ram_pages;  /* mapped pages whose PA intersects OS RAM */
};

struct asi_direct_probe_run {
    uint64_t iova;
    uint64_t physical_address;
    uint64_t length;
    uint8_t stream;         /* index into streams[] */
    uint8_t os_ram;
};

struct asi_direct_probe_result {
    int32_t status;
    bool armed;
    bool registers_read;
    bool runs_truncated;
    uint32_t asc_cpu_control;
    uint32_t asc_cpu_status;
    uint32_t mbox_a2i_control;
    uint32_t mbox_i2a_control;
    uint32_t dart_params[2][3]; /* [disp0, dcp][params1, params3, params4] */
    int32_t fb_status;
    uint64_t fb_iova;
    uint64_t fb_physical_address;
    uint64_t fb_length;
    struct asi_direct_probe_stream streams[ASI_DIRECT_PROBE_STREAMS];
    uint32_t run_count;
    struct asi_direct_probe_run runs[ASI_DIRECT_PROBE_MAX_RUNS];
};

/* Adoption precondition for one stream's inherited root table: every root
 * slot covering [ASI_J813_ARENA_BASE, +ASI_J813_ARENA_LENGTH) must be zero,
 * so the DART runtime only ever claims empty slots and never rewrites an
 * iBoot entry. On failure *first_busy (if given) is the first non-zero slot.
 * Returns ASI_DIRECT_OK or ASI_DIRECT_ERR_AMBIGUOUS. */
int asi_direct_arena_check(const uint64_t root[ASI_DIRECT_ROOT_ENTRIES],
                         uint32_t *first_busy);
int asi_direct_arena_check_ex(const struct asi_dcp_board_config *board,
                            const uint64_t root[ASI_DIRECT_ROOT_ENTRIES],
                            uint32_t *first_busy);

/* Root slot of an IOVA inside the J813 DVA window (as AppleDartHandoffCore
 * computes it); UINT32_MAX outside the window. */
uint32_t asi_direct_root_slot(uint64_t iova);
uint32_t asi_direct_root_slot_ex(const struct asi_dcp_board_config *board,
                               uint64_t iova);

/* An unarmed result: nothing read, only the inventory was accepted. */
void asi_direct_probe_init(struct asi_direct_probe_result *result);
void asi_direct_probe_init_ex(const struct asi_dcp_board_config *board,
                            struct asi_direct_probe_result *result);

/* Read-only collection. Never writes a register or a table entry. A failing
 * stream does not stop the others; result->status is the first hard error
 * (register I/O) or ASI_DIRECT_OK. */
int asi_direct_probe_collect(const struct asi_direct_probe_io *io,
                           struct asi_direct_probe_result *result);
int asi_direct_probe_collect_ex(const struct asi_dcp_board_config *board,
                              const struct asi_direct_probe_io *io,
                              struct asi_direct_probe_result *result);

/* Little-endian record AppleDisplayDirectProbeV1. Returns the byte count, or
 * 0 if the buffer is too small. */
size_t asi_direct_probe_serialize(const struct asi_direct_probe_result *result,
                                uint8_t *out, size_t size);

#endif
