/* SPDX-License-Identifier: MIT */
/* Behaviour derived from the MIT option of the Asahi Linux DCP driver
 * (iomfb_template.c, iomfb_h17p.c at aurora-silicon/linux e50ba38).
 * Copyright The Asahi Linux Contributors */
#ifndef ASI_APPLE_DCP_IOMFB_H17G_CLIENT_CORE_H
#define ASI_APPLE_DCP_IOMFB_H17G_CLIENT_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleDcpIomfbCore.h"

/*
 * H17G (J813 internal panel) IOMFB client: the start-up and client-open
 * sequence and the answers to the DCP's callbacks, as Linux runs them for
 * apple_dcp_hw_t8142 (H17P firmware, H17G method profile).
 *
 * Model: ops.call is synchronous. While a call is outstanding the platform
 * services the DCP and hands every DCP->AP callback to
 * asi_dcp_h17g_client_callback(). A handler that needs a nested call makes it
 * through ops.call and returns afterwards; the runtime acks the callback only
 * when the handler returns. That is Linux's deferred ack (D000, D100, D121,
 * D206, D207, D582).
 *
 * Never emitted: A413 set_digital_out_mode (the boot mode is inherited),
 * A471 update_dfb, A473 set_power_state, a second A411. Swap records come from
 * AppleDcpIomfbV26Core. See tests/H17G-CLIENT-FAILURE-MODEL.md.
 *
 * Portable: no allocation (the platform supplies buffers), no MMIO.
 */

#define ASI_DCP_H17G_REGISTER_WINDOWS 7u /* disp-0..4, bw scratch, doorbell */
#define ASI_DCP_H17G_MAX_MEMDESC 128u    /* id 0 reserved */
#define ASI_DCP_H17G_PROP_MAX_BYTES (1u << 20)
#define ASI_DCP_H17G_CLOCK_REF 0x154u
#define ASI_DCP_H17G_CLOCK_194 0x194u
#define ASI_DCP_H17G_BRIGHTNESS_SCALE_DEFAULT 65536u

enum asi_dcp_h17g_client_status {
    ASI_DCP_H17G_CLIENT_OK = 0,
    /* Not modelled: the runtime answers with zeros and acks. */
    ASI_DCP_H17G_CLIENT_UNHANDLED = 1,
    ASI_DCP_H17G_CLIENT_ERR_ARGUMENT = -330,
    ASI_DCP_H17G_CLIENT_ERR_STATE = -331,
    ASI_DCP_H17G_CLIENT_ERR_CALL = -332,
    ASI_DCP_H17G_CLIENT_ERR_REPLY = -333,
};

/* Methods Linux sends on the H17G path (wire tags: H17G aliases applied). */
enum asi_dcp_h17g_call {
    ASI_DCP_H17G_A000_LATE_INIT_SIGNAL,
    ASI_DCP_H17G_A029_SETUP_VIDEO_LIMITS,      /* H17P A025 */
    ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,   /* H17P A031 */
    ASI_DCP_H17G_A037_DFB_QUERY,               /* H17P A033 */
    ASI_DCP_H17G_A038_GET_DFB_INFO,            /* H17P A034 */
    ASI_DCP_H17G_A039_GET_DFB_COMPRESSION,     /* H17P A035 */
    ASI_DCP_H17G_A103_GET_DFB_LAYOUT,
    ASI_DCP_H17G_A104_SET_DFB_DIMENSIONS,
    ASI_DCP_H17G_A105_COMMIT_DFB_INFO,
    ASI_DCP_H17G_A131_PMU_SERVICE_MATCHED,
    ASI_DCP_H17G_A132_BACKLIGHT_SERVICE_MATCHED,
    ASI_DCP_H17G_A380_DFB_READY_QUERY,
    ASI_DCP_H17G_A385_SET_CREATE_DFB,
    ASI_DCP_H17G_A386_VI_SET_TEMPERATURE_HINT,
    ASI_DCP_H17G_A401_START_SIGNAL,
    ASI_DCP_H17G_A411_SET_DISPLAY_DEVICE,
    ASI_DCP_H17G_A412_IS_MAIN_DISPLAY,
    ASI_DCP_H17G_A414_PIPE_CFG_414,
    ASI_DCP_H17G_A415_PIPE_CFG_415,
    ASI_DCP_H17G_A427_GET_COLOR_REMAP_MODE,
    ASI_DCP_H17G_A445_GET_DFB_STATE,
    ASI_DCP_H17G_A446_CREATE_DEFAULT_FB,
    ASI_DCP_H17G_A450_VIDEO_POWER_SAVINGS,
    ASI_DCP_H17G_A457_FIRST_CLIENT_OPEN,
    ASI_DCP_H17G_A465_SET_DISPLAY_REFRESH_PROPERTIES,
    ASI_DCP_H17G_A468_FLUSH_SUPPORTS_POWER,
    ASI_DCP_H17G_A472_REGISTER_DFB_SURFACE,
    ASI_DCP_H17G_A474_PIPE_QUERY_474,
    ASI_DCP_H17G_A476_PIPE_SET_476,
    ASI_DCP_H17G_A478_PIPE_QUERY_478,
    ASI_DCP_H17G_CALL_COUNT
};

struct asi_dcp_h17g_call_info {
    const char *name;
    char tag[5];       /* H17P method number */
    char wire_tag[5];  /* what goes on the wire for H17G */
    uint32_t in_len, out_len;
};

const struct asi_dcp_h17g_call_info *asi_dcp_h17g_call_info(
    enum asi_dcp_h17g_call call);

/* Callback numbers (0..999) Linux has a handler for on this path. */
bool asi_dcp_h17g_callback_handled(unsigned int number);

struct asi_dcp_h17g_client_ops {
    /* Send `wire_tag` (display order, e.g. "A401") with `in_len` input bytes;
     * block until its ack while servicing callbacks; copy out_len reply
     * bytes to output. 0 on success. */
    int (*call)(void *opaque, const char wire_tag[4], const void *input,
                uint32_t in_len, uint32_t out_len, uint8_t *output);
    /* D451: allocate `size` bytes (already ALIGN(ALIGN(size,4K),16K)) mapped
     * in the DCP stream at a DVA that is also free in the PIODMA stream. */
    int (*alloc_buffer)(void *opaque, uint64_t size, uint64_t *paddr,
                        uint64_t *dva, void **cookie);
    /* D452: map a physical register range into the DCP stream. */
    int (*map_physical)(void *opaque, uint64_t paddr, uint64_t size,
                        uint64_t *dva, void **cookie);
    void (*release)(void *opaque, void *cookie);
    /* D201: map the D451 buffer at the SAME dva in the PIODMA stream. */
    int (*map_piodma)(void *opaque, void *cookie, uint64_t dva);
    void (*unmap_piodma)(void *opaque, void *cookie);
    uint64_t (*wall_clock_ms)(void *opaque);
    /* D127..D129 property transfer buffer (<= 1 MiB). */
    int (*prop_alloc)(void *opaque, size_t size, void **buffer);
    void (*prop_free)(void *opaque, void *buffer);
    /* Optional breadcrumb before every call: chain, step. */
    void (*note)(void *opaque, uint32_t chain, uint32_t step);
    /* Optional exact validated D590 / diagnostic D593 notification. */
    void (*swap_event)(void *opaque, uint32_t swap_id, int completed);
    /* Optional out-of-band DCPEP call (OOBCMD) for S2R wake set_power_state(1). */
    int (*call_oob)(void *opaque, const char wire_tag[4], const void *input,
                    uint32_t in_len, uint32_t out_len, uint8_t *output);
    /* Optional D572 (powerUpDART) notification during S2R stop/wake. */
    void (*dart_power)(void *opaque, uint32_t on);
};

#define ASI_DCP_H17G_NOTE_START 0u /* steps: 1 A401, 2 A427, 3..23 open, 24 A412 */
#define ASI_DCP_H17G_NOTE_BOOT 1u  /* steps 1..14 of the D121 chain */

struct asi_dcp_h17g_window {
    uint64_t base;
    uint64_t length;
};

struct asi_dcp_h17g_memdesc {
    uint8_t used;
    uint8_t physical;
    uint8_t piodma_mapped;
    uint64_t dva;
    uint64_t size;
    void *cookie;
};

struct asi_dcp_h17g_client {
    struct asi_dcp_h17g_client_ops ops;
    void *opaque;
    struct asi_dcp_h17g_window regs[ASI_DCP_H17G_REGISTER_WINDOWS];
    uint32_t reg_count; /* ASI_DCP_H17G_REGISTER_WINDOWS on H17G, 5 on J516c v27.2 */
    uint64_t bw_scratch;
    uint64_t bw_doorbell;
    uint64_t clock_hz;
    uint64_t clocks_hz[2];
    uint32_t clock_count;
    uint8_t proto_v27_2; /* 0 = H17G (26.x), 1 = V27.2/V27.3 (27.x) */
    uint8_t proto_v27_3; /* 1 = V27.3 (26C60/26C62: A521..A542 shifted +1) */
    uint8_t dfb_compression_valid;
    uint8_t dfb_format_valid;
    uint32_t dfb_compression;
    uint32_t dfb_format;
    uint64_t dfb_region_size;
    struct asi_dcp_h17g_memdesc memdesc[ASI_DCP_H17G_MAX_MEMDESC];
    uint8_t *prop;
    uint32_t prop_length;
    uint8_t prop_open;
    uint32_t brightness_scale;
    uint8_t initialized;

    /* Start record. */
    uint8_t start_step;       /* last ASI_DCP_H17G_NOTE_START step issued */
    int32_t start_status;
    uint8_t start_complete;
    uint8_t is_main_display;
    /* D121 record. */
    uint8_t boot_seen;
    uint8_t boot_step;
    int32_t boot_status;
    uint8_t boot_ok;
    uint32_t dfb_width, dfb_height;

    /* Observations for the platform. */
    uint32_t callbacks_handled;
    uint32_t callbacks_unknown;
    uint32_t last_unknown;
    uint32_t short_requests;   /* request shorter than the handler reads */
    uint32_t short_replies;    /* reply area shorter than Linux writes */
    uint32_t last_short;
    uint32_t nested_failures;
    uint32_t swap_completions;
    uint32_t last_swap_id;
    uint32_t swap_aborts;
    uint32_t last_abort_id;
    uint8_t nits_valid;
    uint32_t reported_nits;
    uint32_t nits_reports;     /* D300 NITS reports seen */
    uint32_t backlight_enable_requests;
    uint32_t hotplug_events;
    uint64_t hotplug_connected;
    uint32_t timing_elements_length;
    uint32_t display_attributes_length;
    uint32_t prop_rejects;
    uint32_t memdesc_active;
    uint32_t piodma_rejects;
    uint32_t dart_power_events;
    uint32_t last_dart_power_on;

    /* Firmware 27.2 multi-mode ProMotion timing catalog & active mode state
     * (strictly unused on single-mode H17G panels such as J813). */
    uint32_t timing_match_width;
    uint32_t timing_match_height;
    struct asi_dcp_iomfb_timing_catalog timings;
    uint8_t timings_parsed;
    uint32_t active_refresh_hz;
    uint32_t active_timing_fps_16_16;
    uint32_t active_timing_mode_id;
    uint32_t active_color_mode_id;
    int32_t mode_switch_status;
    uint32_t mode_switch_ret;
};

/* regs[] are by D411/D452 index: disp-0..disp-4, then the bandwidth scratch
 * (D003 scratch) and the doorbell (D003 clock request). clock_hz answers
 * D408 for the reference clock (24 MHz on J813). */
int asi_dcp_h17g_client_init(
    struct asi_dcp_h17g_client *client, const struct asi_dcp_h17g_client_ops *ops,
    void *opaque,
    const struct asi_dcp_h17g_window regs[ASI_DCP_H17G_REGISTER_WINDOWS],
    uint64_t clock_hz);

/* Firmware 27.2 (e.g. T6031 J516c) initialization: uses dcp_methods_27_2
 * tags, v27 callback numbering (D120/D586/D594/D451 0x14/D452-453 lifecycle),
 * indexed provider clocks, explicit D411 reg_count and D003 bw_scratch. */
int asi_dcp_h17g_client_init_v27_2(
    struct asi_dcp_h17g_client *client, const struct asi_dcp_h17g_client_ops *ops,
    void *opaque,
    const struct asi_dcp_h17g_window *regs, uint32_t reg_count,
    uint64_t bw_scratch, uint64_t bw_doorbell,
    const uint64_t *clocks_hz, uint32_t clock_count,
    uint64_t dfb_region_size);

/* Firmware 27.3 (26C60/26C62): same v27 callback numbering as 27.2, with
 * A521..A542 shifted +1 (A526/A529/A534/A535/A536/A538/A540). */
int asi_dcp_h17g_client_init_v27_3(
    struct asi_dcp_h17g_client *client, const struct asi_dcp_h17g_client_ops *ops,
    void *opaque,
    const struct asi_dcp_h17g_window *regs, uint32_t reg_count,
    uint64_t bw_scratch, uint64_t bw_doorbell,
    const uint64_t *clocks_hz, uint32_t clock_count,
    uint64_t dfb_region_size);

/* Callback numbers (0..999) handled on firmware 27.2. */
bool asi_dcp_v27_callback_handled(unsigned int number);

/* One DCP->AP callback. `tag` is display order ("D121"). `output` is the
 * zero-filled reply area (NULL when output_len is 0). Returns OK (answered)
 * or UNHANDLED (not modelled: the runtime answers zeros). */
int asi_dcp_h17g_client_callback(struct asi_dcp_h17g_client *client,
                                 const char tag[4], const uint8_t *input,
                                 uint32_t input_len, uint8_t *output,
                                 uint32_t output_len);

/* After dcpep InitComplete: A401 (the DCP runs D121 and its storm inside it),
 * A427, the 21-step client open, A412. OK only if every call succeeded. */
int asi_dcp_h17g_client_start(struct asi_dcp_h17g_client *client);

/* Firmware 27.2 multi-mode refresh switch (A500 adaptive-sync parameter + A463
 * set_digital_out_mode). Strictly refused on single-mode panels or non-v27.2
 * clients so H17G J813 boot-mode inheritance is never disturbed. */
int asi_dcp_v27_set_refresh_mode(struct asi_dcp_h17g_client *client,
                                 uint32_t target_hz, uint32_t min_vrr_16_16);

/*
 * Display power domain and retention layout for firmware-driven DCP suspend
 * (Linux PR 1941 dcp_s2r_layout). Values for T8142 (J813):
 *   disp_cpu=0x10000, disp_fe=0x318, disp_sys=0x290,
 *   ret_ff=0x11cc (3 off / 0 on), ret_mem=0x11f0 (0 off / 1 on),
 *   dcp_streams=BIT(23)|BIT(24), disp_streams=BIT(0)|BIT(16), pmc_dcp=0.
 */
struct asi_dcp_s2r_layout {
    uint32_t disp_cpu;
    uint32_t disp_fe;
    uint32_t disp_sys;
    uint32_t ret_ff;
    uint32_t ret_mem;
    uint32_t dcp_streams;
    uint32_t disp_streams;
    uint8_t pmc_dcp;
    uint8_t no_secure_port;
    uint8_t fe_first;       /* 1 on T6031 (DISP_FE is child of DISP_CPU) */
    uint8_t has_ps_wr_dis;  /* 1 on T8142 (shared ps-wr-dis bit 6), 0 on T6030/T6031 */
    uint8_t panel_off_only; /* 1 on T6030/T6031: A534(0)/D572(0) panel-off S2R only (Linux hw.s2r=false) */
};

extern const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t8142;
extern const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t6030;
extern const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t6031;
extern const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t8132;
extern const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t6040;
extern const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t6041;

/*
 * Firmware-driven DCP S2R power transition (Linux PR 1941 dcp_s2r_run).
 * When named_calls is true, issues the measured prefix before set_power_state:
 *   A464(0) -> A539 x2 -> A537(1) -> A539 -> A462  (v27.2 wire tags;
 *   A414/A478/A476/A412 on H17G).
 * Then sends set_power_state (A534 on v27.2, A473 on H17G) with the measured
 * 16-byte payload { (u64)on, 0, 0, 0, 0, 0, 0xaa, 0xaa, 0xaa } on OOBCMD
 * when oob is true (required on wake) or CMD when oob is false.
 */
int asi_dcp_h17g_client_s2r_power(struct asi_dcp_h17g_client *client,
                                  bool on, bool named_calls, bool oob);

/*
 * AP link release sent after D572(0) during DCP suspend (Linux PR 1941
 * iomfb_s2r_500): A550 on v27.2 (A500 on H17G) with u32 payload 0xaaaa0000.
 */
int asi_dcp_h17g_client_s2r_release(struct asi_dcp_h17g_client *client);

#endif
