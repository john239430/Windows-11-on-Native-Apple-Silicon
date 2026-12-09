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
};

enum asi_dcp_proto_kind {
    ASI_DCP_PROTO_H17G_26 = 0, /* J813 (T8142, macOS 26.x) */
    ASI_DCP_PROTO_V27_2 = 1,   /* J516c (T6031, macOS 27.2) */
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
};

extern const struct asi_dcp_board_config asi_dcp_board_j813;
extern const struct asi_dcp_board_config asi_dcp_board_j815;
extern const struct asi_dcp_board_config asi_dcp_board_j516c;

const struct asi_dcp_board_config *asi_dcp_board_lookup(uint32_t board_id);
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
