/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_IOMFB_CORE_H
#define ASI_APPLE_DCP_IOMFB_CORE_H

/*
 * IOMFB AP-client bring-up for the DCP "dcpep" endpoint (0x37).
 *
 * The iboot EPIC endpoint (0x23) can drive basic scanout, but the firmware
 * only delivers swap completions (D589) to the AP CLIENT SESSION that
 * `first_client_open` creates.  Without that session, A407/A408 are accepted
 * and never complete -- measured on hardware as `dcpep callbacks seen 0`,
 * `submitted N completed 0`.  This module implements what a client session
 * requires:
 *
 *   1. The version-gated method-tag table.  dcpep method NUMBERS move
 *      between firmware generations; m1n1 gates them on `Ver.check("V >=
 *      V13_5")` (proxyclient/m1n1/fw/dcp/ipc.py:588-592, 619-624, 793-831).
 *      The gate lives HERE, in code, so a wrong-firmware driver build cannot
 *      call `first_client_open` by a number that means `writeDebugInfo`.
 *
 *   2. The start chain (Asahi drivers/gpu/drm/apple/iomfb.c:520-521 ->
 *      iomfb_start, iomfb_v13_3.c:105-110, iomfb_template.c:1440-1476):
 *        A401 start_signal
 *          -> dcp_started -> A426 get_color_remap_mode(mode=6)
 *          -> init_1      -> A449 enable_disable_video_power_savings(0)
 *          -> init_2      -> A456 first_client_open
 *          -> init_3      -> A411 is_main_display
 *          -> dcp->active = true
 *      m1n1's live experiment additionally calls A034
 *      update_notify_clients_dcp before first_client_open
 *      (proxyclient/experiments/dcp.py:127-140); Asahi never does, so it is
 *      deliberately omitted here.
 *
 *   3. The BOOT CALLBACK STORM.  A401 makes DCP call back into the AP many
 *      times before it acknowledges, and for a subset of those callbacks a
 *      zeroed reply is wrong (a `create_*_service` answered false aborts the
 *      corresponding firmware service).  The complete handler set is derived
 *      from Asahi's cb_handlers table (iomfb_v13_3.c:40-105) plus the m1n1
 *      DCPManager (proxyclient/m1n1/fw/dcp/manager.py); every entry below
 *      cites its source.  D120 boot_1 is the hard one: its handler must
 *      issue the nested call chain A373 -> A445 -> A029 -> A466 -> A000 ->
 *      A463 BEFORE the callback is acknowledged (Asahi iomfb_template.c:
 *      608-656 boot_1..boot_done; m1n1 manager.py start_hardware_boot),
 *      which is why the dcpep runtime supports nested synchronous calls.
 *
 * Everything protocol-shaped is pure and host-testable; platform resources
 * (DART mappings, pool allocations, the wall clock) come in through ops.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Compile-time bisect switch; see the note in AppleDcpDcpepRuntimeCore.h.
 * When 0, the breadcrumb hook (the only post-0.1.321 delta in this module)
 * compiles out and the ops table reverts to the 0.1.321 shape. */
#ifndef AGXW_ENABLE_IOMFB_CLIENT
#define AGXW_ENABLE_IOMFB_CLIENT 1
#endif

/* ---- Status codes ---- */

enum asi_dcp_iomfb_status {
    ASI_DCP_IOMFB_OK = 0,
    ASI_DCP_IOMFB_UNHANDLED = 1,
    ASI_DCP_IOMFB_ERR_ARGUMENT = -220,
    ASI_DCP_IOMFB_ERR_STATE = -221,
    ASI_DCP_IOMFB_ERR_CALL = -222,
    ASI_DCP_IOMFB_ERR_UNSUPPORTED = -223,
    ASI_DCP_IOMFB_ERR_PROPERTY = -224,
};

/* ---- Firmware version gate ----
 *
 * m1n1 models many firmware families; the two that matter for the machines
 * this project targets are the V13_5 layout family (J414s macOS 13.5
 * firmware -- the same family Asahi's iomfb_v13_3.c compiles for,
 * DCP_FIRMWARE_V_13_5 in Asahi iomfb.c:418-421) and the pre-13.5 layout
 * (Asahi iomfb_v12_3.c).  ipc.py gates the method NUMBERS on exactly this
 * boundary (`Ver.check("V < V13_5")`).
 */
enum asi_dcp_iomfb_fw {
    ASI_DCP_IOMFB_FW_V12_3 = 0,
    ASI_DCP_IOMFB_FW_V13_5 = 1,
};

/* AP->DCP methods this module can name. */
enum asi_dcp_iomfb_method {
    ASI_DCP_IOMFB_LATE_INIT_SIGNAL = 0,        /* A000 (arg gated, see below) */
    ASI_DCP_IOMFB_SETUP_VIDEO_LIMITS,          /* A029 */
    ASI_DCP_IOMFB_UPDATE_NOTIFY_CLIENTS,       /* A034 */
    ASI_DCP_IOMFB_PMU_SERVICE_MATCHED,         /* A131 */
    ASI_DCP_IOMFB_BACKLIGHT_SERVICE_MATCHED,   /* A132 */
    ASI_DCP_IOMFB_SET_CREATE_DFB,              /* A373 / A357 */
    ASI_DCP_IOMFB_VI_SET_TEMPERATURE_HINT,     /* A374 / A358 */
    ASI_DCP_IOMFB_START_SIGNAL,                /* A401 */
    ASI_DCP_IOMFB_IS_MAIN_DISPLAY,             /* A411 */
    ASI_DCP_IOMFB_SET_DIGITAL_OUT_MODE,        /* A412 */
    ASI_DCP_IOMFB_GET_COLOR_REMAP_MODE,        /* A426 */
    ASI_DCP_IOMFB_CREATE_DEFAULT_FB,           /* A445 / A443 */
    ASI_DCP_IOMFB_VIDEO_POWER_SAVINGS,         /* A449 / A447 */
    ASI_DCP_IOMFB_FIRST_CLIENT_OPEN,           /* A456 / A454 */
    ASI_DCP_IOMFB_LAST_CLIENT_CLOSE,           /* A457 / A455 */
    ASI_DCP_IOMFB_SET_DISPLAY_REFRESH_PROPERTIES, /* A463 / A460 */
    ASI_DCP_IOMFB_FLUSH_SUPPORTS_POWER,        /* A466 / A463 */
    ASI_DCP_IOMFB_ABORT_SWAPS,                 /* A467 / A464 */
    ASI_DCP_IOMFB_SET_POWER_STATE,             /* A472 / A468 */
    ASI_DCP_IOMFB_IS_KEEP_ON_SCREEN,           /* A473 / A469 */
    ASI_DCP_IOMFB_METHOD_COUNT,
};

/*
 * The internal J414s panel's native modes as described by DCP's
 * TimingElements property.  Rates are 16.16 fixed point.  The parser keeps
 * the DCP timing and nested SDR/RGB color IDs together because A412 needs the
 * pair from the same TimingElement.
 */
struct asi_dcp_iomfb_timing_mode {
    uint32_t timing_mode_id;
    uint32_t color_mode_id;
    uint64_t timing_score;
    uint64_t color_score;
    uint32_t h_active;
    uint32_t h_total;
    uint32_t h_front_porch;
    uint32_t h_sync_width;
    uint32_t v_active;
    uint32_t v_total;
    uint32_t v_front_porch;
    uint32_t v_sync_width;
    uint32_t precise_sync_rate;
    uint32_t min_vrr;
    uint32_t max_vrr;
    uint8_t use_swap_timestamps;
    uint8_t valid;
};

struct asi_dcp_iomfb_timing_catalog {
    struct asi_dcp_iomfb_timing_mode hz60;
    struct asi_dcp_iomfb_timing_mode hz120;
    uint32_t modes_seen;
    uint32_t modes_rejected;
    uint8_t complete;
};

/*
 * Parse one complete DCP TimingElements blob.  The function allocates no
 * memory and writes result only after the property syntax has parsed.  A
 * successful parse may still return complete == 0 when the catalog lacks a
 * validated J414s 60 or 120 Hz entry.
 */
int asi_dcp_iomfb_parse_timing_elements(
    const uint8_t *data, size_t data_len,
    struct asi_dcp_iomfb_timing_catalog *result);

/*
 * Parse one complete DCP TimingElements blob matching a specific active panel
 * geometry (active_width x active_height, or 0 x 0 to accept any non-virtual
 * native geometry). Used by firmware 27.2 multi-mode ProMotion panels (J516c
 * 3456x2234 @ 60/120 Hz).
 */
int asi_dcp_iomfb_parse_timing_elements_for_size(
    const uint8_t *data, size_t data_len,
    uint32_t active_width, uint32_t active_height,
    struct asi_dcp_iomfb_timing_catalog *result);

struct asi_dcp_iomfb_property_result {
    struct asi_dcp_iomfb_timing_catalog timing_catalog;
    int32_t timing_status;
    uint8_t has_timing_catalog;
};

/*
 * Format the wire tag ("A456") a method uses on the given firmware.
 * The V13_5 column is ipc.py:793-831 (`else:` branch of `Ver.check("V <
 * V13_5")`) plus :619-624; the V12_3 column is the `if` branch.  Rejects
 * (ASI_DCP_IOMFB_ERR_ARGUMENT) an unknown method/fw.
 */
int asi_dcp_iomfb_call_tag(enum asi_dcp_iomfb_fw fw,
                           enum asi_dcp_iomfb_method method,
                           char tag_out[4]);

/*
 * A000 late_init_signal takes a bool argument on V >= V13_5 and none below
 * (ipc.py:588-592; Asahi mirrors this at iomfb_template.c:81-85 with a
 * DCP_FW_VER >= 13.2 branch).
 */
bool asi_dcp_iomfb_late_init_takes_arg(enum asi_dcp_iomfb_fw fw);

/* ---- DCP->AP callback numbers, V13_5 family ----
 *
 * From ipc.py's `else` (V >= V13_5) branches: UPPipeAP_H13P:596-604,
 * UnifiedPipeline2:668-684, UPPipe2:702-712, PropRelay:715-719,
 * IOMobileFramebufferAP:838-869, ServiceRelay:873-885, MemDescRelay:887-894.
 * Asahi's iomfb_v13_3.c:40-105 binds the same numbers to handlers.
 */
enum asi_dcp_iomfb_cb {
    ASI_DCP_IOMFB_CB_DID_BOOT_SIGNAL = 0,
    ASI_DCP_IOMFB_CB_DID_POWER_ON_SIGNAL = 1,
    ASI_DCP_IOMFB_CB_WILL_POWER_OFF_SIGNAL = 2,
    ASI_DCP_IOMFB_CB_RT_BANDWIDTH_SETUP = 3,
    ASI_DCP_IOMFB_CB_SET_FRAME_SYNC_PROPS = 6,
    ASI_DCP_IOMFB_CB_MATCH_PMU_SERVICE = 100,
    ASI_DCP_IOMFB_CB_GET_DISPLAY_DEFAULT_STRIDE = 101,
    ASI_DCP_IOMFB_CB_SET_NUMBER_PROPERTY = 102,
    ASI_DCP_IOMFB_CB_TRIGGER_USER_CAL_LOADER = 103,
    ASI_DCP_IOMFB_CB_SET_BOOLEAN_PROPERTY = 104,
    ASI_DCP_IOMFB_CB_REMOVE_PROPERTY = 107,
    ASI_DCP_IOMFB_CB_CREATE_PROVIDER_SERVICE = 108,
    ASI_DCP_IOMFB_CB_CREATE_PRODUCT_SERVICE = 109,
    ASI_DCP_IOMFB_CB_CREATE_PMU_SERVICE = 110,
    ASI_DCP_IOMFB_CB_CREATE_IOMFB_SERVICE = 111,
    ASI_DCP_IOMFB_CB_CREATE_BACKLIGHT_SERVICE = 112,
    ASI_DCP_IOMFB_CB_CREATE_NVRAM_SERVICE = 113,
    ASI_DCP_IOMFB_CB_GET_TILING_STATE = 114,
    ASI_DCP_IOMFB_CB_SET_TILING_STATE = 115,
    ASI_DCP_IOMFB_CB_SET_IDLE_CACHING_STATE = 116,
    ASI_DCP_IOMFB_CB_BOOT_1 = 120,
    ASI_DCP_IOMFB_CB_IS_DARK_BOOT = 121,
    ASI_DCP_IOMFB_CB_IS_WAKING_FROM_HIBERNATE = 122,
    ASI_DCP_IOMFB_CB_READ_EDT_DATA = 124,
    ASI_DCP_IOMFB_CB_PROP_START = 126,
    ASI_DCP_IOMFB_CB_PROP_CHUNK = 127,
    ASI_DCP_IOMFB_CB_PROP_END = 128,
    ASI_DCP_IOMFB_CB_ALLOCATE_BANDWIDTH = 129,
    ASI_DCP_IOMFB_CB_MAP_PIODMA = 201,
    ASI_DCP_IOMFB_CB_UNMAP_PIODMA = 202,
    ASI_DCP_IOMFB_CB_MATCH_PMU_SERVICE_2 = 206,
    ASI_DCP_IOMFB_CB_MATCH_BACKLIGHT_SERVICE = 207,
    ASI_DCP_IOMFB_CB_UPDATE_BACKLIGHT_FACTOR_PROP = 208,
    ASI_DCP_IOMFB_CB_GET_TIME = 209,
    ASI_DCP_IOMFB_CB_PR_PUBLISH = 300,
    ASI_DCP_IOMFB_CB_SR_GET_UINT_PROP = 401,
    ASI_DCP_IOMFB_CB_SR_SET_UINT_PROP = 404,
    ASI_DCP_IOMFB_CB_SET_FX_PROP = 406,
    ASI_DCP_IOMFB_CB_SR_GET_CLOCK_FREQUENCY = 408,
    ASI_DCP_IOMFB_CB_SR_MAP_DEVICE_MEMORY = 411,
    ASI_DCP_IOMFB_CB_SR_SET_PROPERTY_DICT = 413,
    ASI_DCP_IOMFB_CB_SR_SET_PROPERTY_INT = 414,
    ASI_DCP_IOMFB_CB_SR_SET_PROPERTY_BOOL = 415,
    ASI_DCP_IOMFB_CB_ALLOCATE_BUFFER = 451,
    ASI_DCP_IOMFB_CB_MAP_PHYSICAL = 452,
    ASI_DCP_IOMFB_CB_RELEASE_MEM_DESC = 454,
    ASI_DCP_IOMFB_CB_SET_PROPERTY_DICT_0 = 552,
    ASI_DCP_IOMFB_CB_SET_PROPERTY_DICT = 561,
    ASI_DCP_IOMFB_CB_SET_PROPERTY_INT = 563,
    ASI_DCP_IOMFB_CB_SET_PROPERTY_BOOL = 565,
    ASI_DCP_IOMFB_CB_SET_PROPERTY_STR = 567,
    ASI_DCP_IOMFB_CB_POWER_UP_DART = 574,
    ASI_DCP_IOMFB_CB_HOTPLUG = 576,
    ASI_DCP_IOMFB_CB_POWERSTATE_NOTIFY = 577,
    ASI_DCP_IOMFB_CB_CREATE_DEFAULT_FB_SURFACE = 582,
    ASI_DCP_IOMFB_CB_CLEAR_DEFAULT_SURFACE = 584,
    ASI_DCP_IOMFB_CB_RESIZE_DEFAULT_FB_SURFACE = 588,
    /* 589 swap_complete and 592 abort_swap are intercepted by the platform's
     * swap tracker BEFORE the client sees them; 591 swap_complete_intent is a
     * pure trace (Asahi iomfb_template.c:1048-1054) whose void ack is
     * correct, so the client claims it to avoid a false "unknown" count. */
    ASI_DCP_IOMFB_CB_SWAP_COMPLETE_INTENT = 591,
    ASI_DCP_IOMFB_CB_ENABLE_BACKLIGHT_MESSAGE = 593,
    ASI_DCP_IOMFB_CB_SET_SYSTEM_CONSOLE_MODE = 594,
    ASI_DCP_IOMFB_CB_IS_DFB_ALLOCATED = 596,
    ASI_DCP_IOMFB_CB_PRESERVE_CONTENTS = 597,
    ASI_DCP_IOMFB_CB_FIND_SWAP_FUNCTION = 598,
};

/* ---- Platform ops ---- */

/*
 * `call` issues a synchronous dcpep method call; while the IOMFB client is
 * handling a callback this is a NESTED call and the platform must route it
 * to a runtime that supports that (asi_dcp_dcpep_runtime does).  Returns 0
 * on success.
 *
 * `alloc_map` allocates `size` bytes (16 KiB granular internally is the
 * platform's business) mapped into the DCP's DART; used by D451
 * allocate_buffer (Asahi iomfb_template.c:336-377 dcpep_cb_allocate_buffer).
 *
 * `map_physical` maps an MMIO physical range into the DCP's DART; used by
 * D452 map_physical and D411 sr_mapDeviceMemoryWithIndex (Asahi
 * iomfb_template.c:427-458, 465-495).  Bounds checking against the display
 * register windows happens in this core, mirroring Asahi's
 * is_disp_register (iomfb_template.c:411-424).
 *
 * `map_piodma`/`unmap_piodma` are OPTIONAL (NULL rejects D201 with EINVAL,
 * the same value Asahi's own reject path returns, iomfb_template.c:295-298).
 * PIODMA is a distinct DART stream (disp0 stream 4: m1n1 manager.py map_buf
 * `disp_dart.iomap(4, ...)`; Asahi maps at the buffer's existing dva into
 * its piodma iommu domain, iomfb_template.c:263-301).
 *
 * `wall_clock_ms` is milliseconds since the UNIX epoch, for D209
 * get_calendar_time_ms (Asahi iomfb_template.c:706-710 uses the realtime
 * clock; m1n1 manager.py get_calendar_time_ms uses time.time_ns()//1e6).
 *
 * `chunk_alloc`/`chunk_free` back the D126..D128 property-dictionary
 * transfer (Asahi iomfb_template.c:512-606).  Optional: without them
 * D126 answers false, which Asahi itself does on allocation failure.
 *
 * `note` is the OPTIONAL bring-up breadcrumb hook, invoked immediately
 * BEFORE each synchronous call of the open chain (chain
 * ASI_DCP_IOMFB_NOTE_OPEN, step enum asi_dcp_iomfb_open_step) and of the
 * nested D120 boot chain (chain ASI_DCP_IOMFB_NOTE_BOOT1, step 1..6 =
 * A373,A445,A029,A466,A000,A463; ASI_DCP_IOMFB_NOTE_BOOT1_DONE on clean
 * completion).  The platform persists the value durably (registry, flushed)
 * before the call is issued, so a bring-up that never returns still names
 * the exact call it died in on the next boot.  It must not block and must
 * tolerate being called from inside a callback handler.
 */
struct asi_dcp_iomfb_ops {
    int (*call)(void *opaque, const char tag[4], const void *input,
                uint32_t input_len, uint32_t output_len, uint8_t *output,
                size_t output_capacity);
    int (*alloc_map)(void *opaque, uint64_t size, uint64_t *dva,
                     void **cookie);
    int (*map_physical)(void *opaque, uint64_t physical, uint64_t size,
                        uint64_t *dva, void **cookie);
    void (*release_mapping)(void *opaque, void *cookie);
    int (*map_piodma)(void *opaque, void *cookie, uint64_t dva,
                      uint64_t *piodma_dva);
    void (*unmap_piodma)(void *opaque, void *cookie);
    uint64_t (*wall_clock_ms)(void *opaque);
    int (*chunk_alloc)(void *opaque, size_t size, void **buffer);
    void (*chunk_free)(void *opaque, void *buffer);
    /* Bring-up breadcrumb hook.  Kept as an unconditional struct FIELD in
     * every bisect configuration (it is embedded-struct data, so its
     * presence pins AGXW_ADAPTER's size/offsets); only the call site that
     * invokes it, iomfb_note below, compiles to nothing when the IOMFB
     * client is switched off. */
    void (*note)(void *opaque, uint32_t chain, uint32_t step);
};

/* Breadcrumb chains for ops.note. */
#define ASI_DCP_IOMFB_NOTE_OPEN 0u
#define ASI_DCP_IOMFB_NOTE_BOOT1 1u
/* Step value reported on NOTE_BOOT1 when the nested chain completed; the
 * per-call steps are 1..6, so a stuck boot always reads as the dying call
 * and never as "done". */
#define ASI_DCP_IOMFB_NOTE_BOOT1_DONE 7u

/* Mirrors Asahi's DCP_MAX_MAPPINGS (dcp-internal.h:55). */
#define ASI_DCP_IOMFB_MAX_MEMDESC 128u
/* Mirrors Asahi's MAX_DISP_REGISTERS (dcp-internal.h). */
#define ASI_DCP_IOMFB_MAX_DISP_REGISTERS 8u
/* Upper bound for one D126..D128 property-dictionary transfer.  The largest
 * observed blobs (TimingElements) are tens of KiB; 4 MiB is comfortably
 * above and still refuses a runaway length before allocation. */
#define ASI_DCP_IOMFB_PROP_MAX_BYTES (4u * 1024u * 1024u)

/* Linux EINVAL: the value Asahi's D201 reject path returns
 * (iomfb_template.c:295-298 `.ret = EINVAL`). */
#define ASI_DCP_IOMFB_MAP_PIODMA_REJECT 22u

/* t8103 clock rate m1n1 answers D408 with unconditionally
 * (manager.py sr_getClockFrequency).  UNVERIFIED for t602x -- Asahi reads
 * the real clk (iomfb_template.c:460-463) which no source here names. */
#define ASI_DCP_IOMFB_CLOCK_FREQUENCY UINT64_C(533333328)

/* j314c PMU temperature value Asahi returns for the mini-LED
 * SUMP/Temperature query (iomfb_template.c:219-239). */
#define ASI_DCP_IOMFB_MINI_LED_TEMPERATURE UINT64_C(3029)

struct asi_dcp_iomfb_reg {
    uint64_t base;
    uint64_t length;
};

struct asi_dcp_iomfb_memdesc {
    uint8_t used;
    uint8_t is_physical;
    uint8_t piodma_mapped;
    uint64_t dva;
    uint64_t size;
    void *cookie;
};

/* One D411 register mapping per index; the protocol returns no descriptor
 * id for these, so they live until reset (Asahi likewise never unmaps its
 * dma_map_resource results, iomfb_template.c:465-495). */
struct asi_dcp_iomfb_reg_mapping {
    uint8_t mapped;
    uint64_t dva;
    void *cookie;
};

/* Chain steps for telemetry. */
enum asi_dcp_iomfb_open_step {
    ASI_DCP_IOMFB_STEP_NONE = 0,
    ASI_DCP_IOMFB_STEP_START_SIGNAL = 1,       /* A401 */
    ASI_DCP_IOMFB_STEP_COLOR_REMAP = 2,        /* A426 */
    ASI_DCP_IOMFB_STEP_POWER_SAVINGS = 3,      /* A449 */
    ASI_DCP_IOMFB_STEP_FIRST_CLIENT_OPEN = 4,  /* A456 */
    ASI_DCP_IOMFB_STEP_IS_MAIN_DISPLAY = 5,    /* A411 */
    ASI_DCP_IOMFB_STEP_DONE = 6,
};

struct asi_dcp_iomfb_client {
    enum asi_dcp_iomfb_fw fw;
    struct asi_dcp_iomfb_ops ops;
    void *opaque;

    /* Display register windows, by the index space DCP uses in D411/D452.
     * On J414s/t6020: [0..3] are the dcp node's disp reg windows and [4] is
     * the pmgr bandwidth-scratch window (Asahi dcp.c:870-899
     * dcp_get_disp_regs + t602x-die0.dtsi:615-627). */
    struct asi_dcp_iomfb_reg regs[ASI_DCP_IOMFB_MAX_DISP_REGISTERS];
    uint32_t reg_count;
    /* D3 rt_bandwidth scratch: regs[bw_scratch_index].base +
     * bw_scratch_offset (Asahi dcp.c:794-818; t602x: index 4, offset
     * 0x1208 from `apple,bw-scratch = <&pmgr_dcp 0 4 0x1208>`,
     * t602x-die0.dtsi:627).  t602x has no bandwidth DOORBELL (dcp.c:890-896
     * gates it on a property only t8103 has), so D3's reg_doorbell stays 0. */
    uint32_t bw_scratch_index;
    uint32_t bw_scratch_offset;
    /* J414s has a mini-LED panel; gates the SUMP/Temperature answer in D401
     * exactly as Asahi's dcp->panel.has_mini_led does
     * (iomfb_template.c:219-239). */
    uint8_t has_mini_led;
    uint8_t panel_16;

    struct asi_dcp_iomfb_memdesc memdesc[ASI_DCP_IOMFB_MAX_MEMDESC];
    struct asi_dcp_iomfb_reg_mapping
        reg_mapping[ASI_DCP_IOMFB_MAX_DISP_REGISTERS];

    /* D126..D128 property transfer in flight. */
    uint8_t *chunk_data;
    uint32_t chunk_length;

    /* ---- telemetry (all monotonic within one client lifetime) ---- */
    uint32_t callbacks_handled;
    uint32_t callbacks_unknown;
    uint32_t last_unknown_id;
    uint32_t size_mismatches;
    uint32_t last_mismatch_id;
    uint32_t memdesc_allocs;
    uint32_t memdesc_active;
    uint32_t piodma_requests;
    uint32_t piodma_rejects;
    uint32_t hotplug_events;
    uint32_t last_hotplug_value;
    uint8_t boot1_seen;
    int32_t boot1_status;      /* first failing nested-call status, or OK */
    uint8_t boot1_step;        /* 0 none; 1..6 = A373,A445,A029,A466,A000,A463 */

    /* ---- open-chain record ---- */
    uint8_t open_attempted;
    uint8_t open_complete;
    uint8_t open_step;         /* enum asi_dcp_iomfb_open_step reached */
    int32_t open_status;       /* ASI_DCP_IOMFB_OK or first failure */
    uint32_t start_signal_ret; /* A401's u32 return, recorded not judged */
    uint32_t color_remap_ret;
    int32_t power_savings_ret;
    uint8_t is_main_display;
};

/*
 * Initialize.  Only ASI_DCP_IOMFB_FW_V13_5 is accepted: the callback-number
 * table above is the V13_5 one, and answering a V12_3 storm with V13_5
 * semantics would be exactly the kind of silent renumbering bug the tag gate
 * exists to prevent.  (asi_dcp_iomfb_call_tag still serves both versions so
 * the gate itself is testable.)  `regs`/`reg_count` and the bw-scratch
 * coordinates come from the platform's resource inventory.
 */
int asi_dcp_iomfb_client_init(struct asi_dcp_iomfb_client *client,
                              enum asi_dcp_iomfb_fw fw,
                              const struct asi_dcp_iomfb_ops *ops,
                              void *opaque,
                              const struct asi_dcp_iomfb_reg *regs,
                              uint32_t reg_count, uint32_t bw_scratch_index,
                              uint32_t bw_scratch_offset,
                              bool has_mini_led);

/*
 * Handle one DCP->AP callback.  `output` is the pre-zeroed reply region (or
 * NULL when output_len == 0).  Returns ASI_DCP_IOMFB_OK when handled (the
 * platform then lets the runtime acknowledge), ASI_DCP_IOMFB_UNHANDLED when
 * the tag is not modeled or its lengths contradict the model (the platform
 * declines; the runtime still acknowledges with zeros, per the governing
 * rule in AppleDcpDcpepRuntimeCore.h).
 */
int asi_dcp_iomfb_client_callback(struct asi_dcp_iomfb_client *client,
                                  const char tag[4], const uint8_t *input,
                                  uint32_t input_len, uint8_t *output,
                                  uint32_t output_len);

/* The result form is identical except that a D128 TimingElements callback
 * writes the parsed catalog before freeing the transfer buffer.  It allocates
 * nothing and leaves the client layout unchanged, which matters because the
 * unified miniport embeds this struct in its crash-snapshot-pinned adapter. */
int asi_dcp_iomfb_client_callback_result(
    struct asi_dcp_iomfb_client *client, const char tag[4],
    const uint8_t *input, uint32_t input_len, uint8_t *output,
    uint32_t output_len, struct asi_dcp_iomfb_property_result *property_result);

/*
 * Run the client-open chain (A401 .. A411).  Storm callbacks arrive through
 * asi_dcp_iomfb_client_callback while the A401 call is outstanding.  Returns
 * ASI_DCP_IOMFB_OK only when EVERY step's call transport succeeded; the
 * caller may then publish the client-open fact.  On failure the per-step
 * record says exactly where it stopped, and no rollback is attempted --
 * the caller keeps its non-dcpep display path untouched.
 */
int asi_dcp_iomfb_client_open(struct asi_dcp_iomfb_client *client);

/* Pure A412 request packing, followed by the client helper that dispatches
 * it through ops.call.  Deadline selection belongs to that platform op. */
int asi_dcp_iomfb_pack_set_digital_out_mode(uint32_t color_mode_id,
                                            uint32_t timing_mode_id,
                                            uint8_t request[8]);
int asi_dcp_iomfb_client_set_digital_out_mode(
    struct asi_dcp_iomfb_client *client, uint32_t color_mode_id,
    uint32_t timing_mode_id, uint32_t *firmware_result);

/* A472 set_power_state: the only way to blank or wake the panel once the client
 * is open.  The iBoot endpoint's SET_POWER is for the time before that. */
int asi_dcp_iomfb_client_set_power_state(struct asi_dcp_iomfb_client *client,
                                         bool on, uint32_t *firmware_result);

/*
 * Release every resource the storm allocated (memdescs, register mappings,
 * the chunk buffer) through the ops, and clear the open record.  Call only
 * after the firmware is quiesced -- DCP may reference the mapped buffers
 * until then.
 */
void asi_dcp_iomfb_client_reset(struct asi_dcp_iomfb_client *client);

#endif
