/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_DIRECT_SESSION_CORE_H
#define ASI_APPLE_DISPLAY_DIRECT_SESSION_CORE_H

/*
 * J813 (Mac17,3, T8142) DCP session: adopt the DCP that iBoot left running and
 * bring IOMFB up the way Linux e50ba38 does (apple_dcp_hw_t8142,
 * adopt_live_session; linux-j813-dcp-startup-spec.md sections 1-3):
 *
 *   RTKit WAKE (INIT, HELLO, EPMAP, STARTEP 1 2 3 4 8 [0xa], IOP and AP power
 *   ON), STARTEP 0x20 + AFK rings (drained, nothing sent on them), STARTEP
 *   0x2d (never answered), STARTEP 0x37, 1 MiB shared memory, SET_SHMEM,
 *   InitComplete, then the H17G IOMFB client: A401, A427, client open, A412.
 *
 * Portable: every register, page and clock comes through ops, so the same
 * code runs in the kernel driver and against the simulated DCP in
 * tests/AppleDisplayDirectSessionCoreTests.c. Failure model:
 * tests/DIRECT-SESSION-FAILURE-MODEL.md.
 *
 * Ownership rules this core enforces:
 * - The ASC CPU is never written. The ops carry no CPU write; a write the
 *   RTKit runtime might attempt is refused and counted (cpu_writes_refused).
 * - DART: only the arena [ASI_J813_ARENA_BASE, +ASI_J813_ARENA_LENGTH) of
 *   streams 23 (DCP), 16 (PIODMA) and 0 (scanout) is used, and only if every
 *   root slot covering it is empty. iBoot's entries are never rewritten.
 * - Nothing handed to the firmware is ever freed by a failure path: a failed
 *   start leaves every buffer allocated and mapped. Only the firmware's own
 *   release (D454/D202) unmaps a buffer.
 * - Waits are bounded: RTKit steps by the poll limit, the AFK start ack by
 *   1 s, InitComplete by 1 s and the IOMFB start by 3 s (Linux start_done).
 */

#include "AppleDisplayDirectCore.h"
#include "../AppleDcp/AppleDcpAfkTransportCore.h"
#include "../AppleDcp/AppleDcpDcpepRuntimeCore.h"
#include "../AppleDcp/AppleDcpIomfbV26ClientCore.h"
#include "../AppleDcp/AppleDcpIomfbV26Core.h"
#include "../AppleDcp/AppleDcpIomfbV27Core.h"
#include "../AppleDcp/AppleDcpSystemV26Core.h"
#include "../AppleDcp/AppleDcpRtkitTransportCore.h"

#include <stddef.h>
#include <stdint.h>

#define ASI_DIRECT_EP_SYSTEM 0x20u
#define ASI_DIRECT_EP_REMOTE_ALLOC 0x2du
#define ASI_DIRECT_EP_IOMFB 0x37u

#define ASI_DIRECT_SESSION_SHMEM_SIZE 0x100000u
#define ASI_DIRECT_SESSION_AFK_START_US UINT64_C(1000000)
#define ASI_DIRECT_SESSION_START_US UINT64_C(3000000)
#define ASI_DIRECT_SESSION_AFK_DRAIN_LIMIT 1024u
#define ASI_DIRECT_SESSION_MAX_BUFFERS 32u
#define ASI_DIRECT_SESSION_PAGE_SIZE 0x4000u

enum asi_direct_stream_index {
    ASI_DIRECT_STREAM_DCP = 0,     /* DCP DART sid 23 */
    ASI_DIRECT_STREAM_PIODMA = 1,  /* disp0 DART sid 16 */
    ASI_DIRECT_STREAM_SCANOUT = 2, /* disp0 DART sid 0 */
    ASI_DIRECT_STREAM_COUNT = 3,
};

enum asi_direct_session_status {
    ASI_DIRECT_SESSION_OK = 0,
    ASI_DIRECT_SESSION_ERR_ARGUMENT = -340,
    ASI_DIRECT_SESSION_ERR_ARENA = -341,
    ASI_DIRECT_SESSION_ERR_DART = -342,
    ASI_DIRECT_SESSION_ERR_RTKIT = -343,
    ASI_DIRECT_SESSION_ERR_ENDPOINT = -344,
    ASI_DIRECT_SESSION_ERR_POWER = -345,
    ASI_DIRECT_SESSION_ERR_SHMEM = -346,
    ASI_DIRECT_SESSION_ERR_DCPEP = -347,
    ASI_DIRECT_SESSION_ERR_CLIENT = -348,
    ASI_DIRECT_SESSION_ERR_STATE = -349,
    ASI_DIRECT_SESSION_ERR_CRASHED = -350,
    ASI_DIRECT_SESSION_ERR_SWAP = -351,   /* A406/A408 failed or rejected */
    ASI_DIRECT_SESSION_ERR_SCANOUT = -352,/* restore surface does not fit */
    ASI_DIRECT_SESSION_ERR_BUSY = -353,   /* gate 8: a flip did not complete in time */
    /* Range build, rulings E and F: the owner stopped. */
    ASI_DIRECT_SESSION_ERR_DART_TIMEOUT = -354, /* an invalidate timed out */
    ASI_DIRECT_SESSION_ERR_DART_MOVED = -355,   /* the DART record left baseline */
    ASI_DIRECT_SESSION_ERR_OCCLUDED = -356,     /* panel powered off (child D3) */
};

/* Gate 5d swaps (failure model items 17, 22). */
#define ASI_DIRECT_SWAP_CALL_US UINT64_C(500000)
#define ASI_DIRECT_SWAP_COMPLETE_US UINT64_C(500000)
#define ASI_DIRECT_PANEL_MAX_NITS 500u
#define ASI_DIRECT_RESTORE_DEFAULT_NITS 100u
#define ASI_DIRECT_PRIMARY_SLOT 2u
/* H17G hardware cursor overlay slot (above primary slot 2) and its fixed tail
 * sub-range in window 0 (pages 2032..2043, 192 KiB = 3 x 64 KiB buffers),
 * consuming zero extra 32 MiB DART windows. */
#define ASI_DIRECT_CURSOR_SLOT 3u
#define ASI_DIRECT_CURSOR_ARENA_OFFSET UINT64_C(0x1fc0000)
#define ASI_DIRECT_CURSOR_ARENA_MAX_BYTES UINT64_C(0x40000)

/* iBoot's scanout, mapped by iBoot in streams 0 and 23 (boot-56 probe:
 * IOVA 0x10001f34000, PA 0x103e1e40000) and refreshed by Aura with the
 * Windows desktop. Never ours to map or release. */
struct asi_direct_scanout {
    uint64_t iova;
    uint64_t length;
    uint32_t width, height, stride;
    uint32_t format; /* ASI_DIRECT_SCANOUT_*; zero is iBoot's L10R scanout */
    uint8_t colorspace; /* 0=P3-D65 default, 2=BT709, 9=BT2020, 12=P3-D65 */
    uint8_t xfer_func;  /* 0=sRGB, 1=PQ (ST2084), 2=Linear */
    uint32_t edr_headroom_x1000; /* 0 or 1000 = 1.0x SDR; up to 16000 = 16.0x XDR */
};

#define ASI_DIRECT_SCANOUT_L10R 0u  /* iBoot's X2R10G10B10 scanout */
#define ASI_DIRECT_SCANOUT_BGRA8 1u /* Windows' framebuffer (XRGB8888) */
#define ASI_DIRECT_SCANOUT_MAP_MAX UINT64_C(0x4000000) /* 64 MiB */

struct asi_direct_swap_result {
    uint32_t swap_id;
    int32_t status;        /* ASI_DIRECT_SESSION_* */
    int32_t call_status;   /* dcpep status of the failing call */
    uint32_t start_ret;    /* A406 reply status */
    uint32_t submit_ret;   /* A408 reply status */
    uint8_t submitted;
    uint8_t completed;     /* D590 named this swap */
    uint32_t completions_before;
    uint64_t start_us;     /* from session start */
    uint64_t submit_us;
    uint64_t complete_us;
};

/* Last step entered; with `status` it names where a start stopped. */
enum asi_direct_session_step {
    ASI_DIRECT_STEP_IDLE = 0,
    ASI_DIRECT_STEP_ARENA = 1,
    ASI_DIRECT_STEP_DART = 2,
    ASI_DIRECT_STEP_RTKIT = 3,
    ASI_DIRECT_STEP_ENDPOINTS = 4,
    ASI_DIRECT_STEP_POWER = 5,
    ASI_DIRECT_STEP_AFK = 6,
    ASI_DIRECT_STEP_REMOTE_ALLOC = 7,
    ASI_DIRECT_STEP_IOMFB_EP = 8,
    ASI_DIRECT_STEP_SHMEM = 9,
    ASI_DIRECT_STEP_INIT_COMPLETE = 10,
    ASI_DIRECT_STEP_CLIENT = 11,
    ASI_DIRECT_STEP_RUNNING = 12,
};

/* Wired, zeroed, CPU-mapped memory described by 16-KiB DART pages. */
struct asi_direct_pages {
    uint8_t *cpu_address;
    size_t size;
    const uint64_t *physical_pages;
    size_t page_count;
    void *cookie;
};

struct asi_direct_dart_snapshot; /* below; the ops take a pointer */

struct asi_direct_session_ops {
    /* ASC registers, offsets from the ASC base (disp-3 + 0x600000). Read
     * only: there is deliberately no write. */
    uint32_t (*cpu_read32)(void *opaque, uint32_t offset);
    /* Mailbox registers, offsets from the mailbox base (disp-3 + 0x608000). */
    uint32_t (*mailbox_read32)(void *opaque, uint32_t offset);
    uint64_t (*mailbox_read64)(void *opaque, uint32_t offset);
    void (*mailbox_write64)(void *opaque, uint32_t offset, uint64_t value);
    void (*dma_read_barrier)(void *opaque);
    void (*dma_write_barrier)(void *opaque);
    /* `size` is a multiple of 16 KiB. */
    int (*allocate_pages)(void *opaque, size_t size,
                          struct asi_direct_pages *pages);
    void (*release_pages)(void *opaque, struct asi_direct_pages *pages);
    /* One zeroed, physically contiguous, 16-KiB-aligned table page. */
    int (*allocate_table)(void *opaque, uint64_t **cpu_address,
                          uint64_t *physical_address);
    void (*release_table)(void *opaque, uint64_t *cpu_address,
                          uint64_t physical_address);
    void (*publish_barrier)(void *opaque);
    /* T8110 FLUSH_SID for `sid` (23 on the DCP DART, 0/16 on disp0's). */
    int (*invalidate)(void *opaque, uint32_t sid);
    /* Range build: the T8110 v2.2+ range form over [first, last] (DVA bytes,
     * last inclusive), Linux e50ba38's fw_mirror form. Only the scanout
     * stream uses it, after the core's guards. */
    int (*invalidate_range)(void *opaque, uint32_t sid, uint64_t first,
                            uint64_t last);
    /* Range build: read (never write) the display DARTs' fault state into
     * snap's register fields; 0 when read. */
    int (*dart_errors)(void *opaque, struct asi_direct_dart_snapshot *snap);
    /* Bounded yield after an empty mailbox poll: no DCP interrupt reaches
     * Windows, so the session polls. Non-zero aborts the wait. */
    int (*pump)(void *opaque);
    uint64_t (*now_us)(void *opaque);
    uint64_t (*wall_clock_ms)(void *opaque);
    int (*prop_alloc)(void *opaque, size_t size, void **buffer);
    void (*prop_free)(void *opaque, void *buffer);
    /* Optional. RTKit reported a crash. crashlog->cpu_address is NULL when
     * the firmware placed the crashlog itself (the J813 case). */
    void (*crashed)(void *opaque,
                    const struct ntasi_rtkit_shared_buffer *crashlog);
    /* Optional. Unshifted hardware continuous counter scaled to DCP firmware
     * 27.x's 24 MHz timebase (Linux dcp_swap_time()). Required for 120 Hz
     * ProMotion panels: with swap.timestamp == 0, DCP completes swaps only on
     * every second vblank (60 Hz). NULL preserves legacy zero-timestamp swaps. */
    uint64_t (*now_ticks_24mhz)(void *opaque);
    /* Optional. Stream-aware whole-SID invalidation; required when sid_dcp ==
     * sid_scanout (e.g. J313 where both dart-dcp and dart-disp0 use SID 0).
     * When NULL, the session falls back to invalidate(opaque, sid). */
    int (*invalidate_stream)(void *opaque, uint32_t stream, uint32_t sid);
    /* Optional S2R hooks (NULL on non-S2R builds/boards). */
    void (*cpu_write32)(void *opaque, uint32_t offset, uint32_t value);
    int (*s2r_disp_dart_streams)(void *opaque, uint32_t on);
    int (*s2r_power_down)(void *opaque);
    int (*s2r_power_up)(void *opaque);
    /* Optional. Atomic 128-bit mailbox accessors required for ASCWrap v8
     * post-office mailboxes (J804 / T8152). */
    void (*mailbox_read_pair)(void *opaque, uint32_t offset, uint64_t *lo,
                              uint64_t *hi);
    void (*mailbox_write_pair)(void *opaque, uint32_t offset, uint64_t lo,
                               uint64_t hi);
};

struct asi_direct_session_config {
    /* CPU mappings (read-write) of each stream's inherited root table,
     * indexed by enum asi_direct_stream_index. */
    uint64_t *roots[ASI_DIRECT_STREAM_COUNT];
    /* The seven register windows the H17G client hands to D411. */
    struct asi_dcp_h17g_window regs[ASI_DCP_H17G_REGISTER_WINDOWS];
    uint64_t clock_hz;
    /* Polls per RTKit wait; size it with the pump's interval to ~1 s. */
    uint32_t poll_limit;
    /* 0: the whole start. ASI_DIRECT_STEP_POWER: gate 5b, stop once RTKit is
     * awake and powered, before any application endpoint. */
    uint32_t last_step;
    /* Optional board descriptor; NULL defaults to &asi_dcp_board_j813. */
    const struct asi_dcp_board_config *board;
    /* Optional iBoot DFB region size for v27.2 A533 / v27.3 A534 registration (0 = default). */
    uint64_t dfb_region_size;
    /* Optional enum asi_dcp_proto_override (0 = use board->proto). */
    uint32_t proto_override;
    /* 1: S2R stops after Step 2 A534(0)/D572(0) panel-off, keeping DCP firmware
     * and DISP PMGR domains alive (T6031 Linux hw.s2r=false / pmp_report_disp). */
    uint8_t s2r_panel_off_only;
};

/* Linux dcp_get_disp_regs() on J813: disp-0..4, bw scratch, bw doorbell. */
extern const struct asi_dcp_h17g_window
    asi_direct_dcp_registers[ASI_DCP_H17G_REGISTER_WINDOWS];

struct asi_direct_session;

/* Where reports go while a gate window is open: counts, minimum and last
 * value of D300 NITS properties and of powerlog mNits reports. Any slot may
 * be NULL. Filled where each report is parsed, so a report that arrives
 * inside a swap call or a completion wait is not lost. */
struct asi_direct_report_window {
    uint32_t *d300_reports, *d300_min, *d300_last;
    uint32_t *mnits_reports, *mnits_min, *mnits_last;
};

struct asi_direct_stream_context {
    struct asi_direct_session *session;
    uint32_t sid;
    uint32_t stream; /* enum asi_direct_stream_index */
    /* Range build: the DVAs the next scanout-stream invalidate may cover
     * (set by map_scanout around each handoff call; never a whole stream). */
    uint64_t range_first, range_last;
    uint8_t range_pending;
    /* The display domains are off: the invalidate is owed, not sent. Set by
     * asi_direct_external_unmap around its handoff call only. */
    uint8_t range_dark;
};

/* Item 78: the post-start timeline (the coordinator's ask after boot 109):
 * every swap call's send and reply, every callback, the crash notice, a
 * late reply. A ring of the last ASI_DIRECT_TIMELINE events; times in 10-us
 * units from the session start (11.9 h range). */
#define ASI_DIRECT_TIMELINE 64u
#define ASI_DIRECT_EV_SEND 1u     /* tag: A406/A408; value: swap id */
#define ASI_DIRECT_EV_REPLY 2u    /* value: swap id (A406) or firmware status */
#define ASI_DIRECT_EV_FAIL 3u     /* value: the call's dcpep status */
#define ASI_DIRECT_EV_CALLBACK 4u /* tag: Dnnn; value: last swap id */
#define ASI_DIRECT_EV_CRASH 5u    /* value: low half of the last RTKit rx */
#define ASI_DIRECT_EV_LATE 6u     /* tag: the owed call; value: ms late */
#define ASI_DIRECT_EV_WAIT 7u     /* tag: D590; value: pending swap id */
#define ASI_DIRECT_FRAME_DONE_RING 256u
#define ASI_DIRECT_DISPATCH_OTHER 0u
#define ASI_DIRECT_DISPATCH_SERVICE 1u
#define ASI_DIRECT_DISPATCH_FLIP_WAIT 2u
struct asi_direct_frame_done {
    uint32_t t10us, swap_id, source; /* dispatch time, not firmware send time */
};
struct asi_direct_event {
    uint32_t t10us;
    uint8_t kind;
    char tag[4];
    uint32_t value;
};

/* A D451 buffer or a D452 register mapping. */
struct asi_direct_session_buffer {
    struct asi_direct_pages pages; /* D451 only */
    uint64_t iova;               /* 16-KiB aligned */
    uint64_t length;             /* mapped bytes */
    uint8_t used;
    uint8_t physical;            /* D452 */
    uint8_t piodma_mapped;
    uint8_t release_pending;     /* an unmap failed: pages stay owned */
};

#define ASI_DIRECT_SYSLOG_LINES 8u  /* items 88-95: syslog lines kept */
#define ASI_DIRECT_UNMAP_LOG 16u     /* ruling C: DCP-driven unmaps kept */

/* Range build, item D1: one read-only look at the DARTs' fault state.
 * disp0: exception bitmap word 0 (+0x4000), BLOCK_ERROR (+0x704), sid 0's
 * record (+0x8000) and PIODMA sid 16; the DCP DART: bitmap,
 * BLOCK_ERROR, sid 23's record. */
struct asi_direct_dart_snapshot {
    uint32_t taken;  /* how many times this slot was filled */
    int32_t status;  /* 0 read; else why not */
    uint32_t t10us;  /* since session start */
    uint32_t batch;  /* map batch or burst batch number */
    uint32_t disp0_bitmap, disp0_block, sid0_status, sid0_lo, sid0_hi;
    uint32_t dcp_bitmap, dcp_block, sid23_status, sid23_lo, sid23_hi;
    uint32_t kind;   /* 1 map batch, 2 burst batch, 3 baseline, 4 crash,
                        5 collect, 6 first D590, 7 burst control */
    uint32_t disp0_diag, dcp_diag; /* DIAG_LOCK +0x210 (bit 1 lock on error) */
    uint32_t sid16_status, sid16_lo, sid16_hi;
};
#define ASI_DIRECT_DART_DIAG_LOCK 0x210u
#define ASI_DIRECT_DART_SNAPSHOT_WORDS 20u
#define ASI_DIRECT_RING_RECORDS 8u  /* items 88-95: ep 0x20 records kept */

struct asi_direct_session {
    struct asi_direct_session_ops ops;
    void *opaque;
    struct asi_direct_session_config config;
    const struct asi_dcp_board_config *board;
    uint32_t proto; /* effective enum asi_dcp_proto_kind */
    struct asi_direct_stream_context streams[ASI_DIRECT_STREAM_COUNT];
    struct ntasi_dart_handoff_runtime dart[ASI_DIRECT_STREAM_COUNT];
    struct ntasi_asc_transport asc;
    struct asi_dcp_rtkit_transport rtkit;
    struct asi_dcp_afk_transport afk;
    struct asi_dcp_dcpep_runtime dcpep;
    struct asi_dcp_h17g_client client;
    /* Exclusive v3 backend hooks, serialized with all session calls. */
    void *scanout_opaque;
    int (*scanout_prepare)(void *opaque, uint32_t swap_id);
    void (*scanout_event)(void *opaque, uint32_t swap_id, int completed);
    struct ntasi_rtkit_shared_buffer shmem;
    struct asi_direct_session_buffer buffers[ASI_DIRECT_SESSION_MAX_BUFFERS];

    /* Record. */
    uint32_t step;   /* enum asi_direct_session_step */
    int32_t status;  /* first failure, ASI_DIRECT_SESSION_* */
    int32_t cause;   /* the lower layer's status behind it */
    uint32_t first_busy_slot; /* ERR_ARENA: stream << 16 | slot */
    uint8_t started;
    uint8_t crashed;
    uint8_t serviceable; /* RTKit is up: service() may run */
    uint8_t stopped_early; /* config.last_step reached */
    /* S2R DCP power-off / warm-restart state machine (T8142 / Linux PR 1941). */
    enum asi_direct_s2r_state {
        ASI_DIRECT_S2R_RUNNING = 0,      /* DCP CPU running, domains powered */
        ASI_DIRECT_S2R_IDLE_OR_STOPPED,   /* RTKit idle/stopped, domains may still be on */
        ASI_DIRECT_S2R_DOMAINS_OFF,       /* Display domains powered off */
        ASI_DIRECT_S2R_FAULTED,           /* Unrecoverable error, needs power cycle */
        ASI_DIRECT_S2R_REFUSED_OFF,       /* Panel off, idle refused: firmware left running */
    } s2r_state;
    uint8_t s2r_d572_seen;
    uint32_t s2r_d572_on;
    uint32_t s2r_last_step;
    int32_t s2r_last_status;
    uint32_t s2r_suspends;
    uint32_t s2r_resumes;
    int32_t s2r_last_dcpep_status;
    uint8_t s2r_534_failed; /* A534 OOB failed during resume, use in-band fallback */
    uint32_t s2r_last_call_idx;
    /* Item 72: the J813 firmware never announces a crashlog buffer at boot
     * (EPMAP has no endpoint 1), so the first crashlog message after RTKit
     * is up IS the crash (boots 77, 83, 85: last rx 0x116100070c4000, then
     * silence). crashlog_at_boot keeps a firmware that did announce one at
     * boot on the RTKit runtime's own "second request" rule. */
    uint8_t crashlog_at_boot;
    uint64_t crash_us;     /* from start_us; 0 = no crash seen */
    /* Item 73: a top-level swap call abandoned at its deadline. Nothing
     * else is sent on CMD while it is owed (channel_dirty), so its packet is
     * the only one outstanding and the next CMD ACK is its reply: matching
     * it returns the channel to clean (Linux keeps the call on the channel
     * stack and completes it late the same way). */
    struct {
        uint8_t active;
        uint8_t draining;  /* inside swap_call's final drain */
        uint8_t matched;   /* the final drain found the reply */
        uint32_t method;   /* enum asi_dcp_h17g_method */
        uint32_t offset, in_len, out_len;
        uint64_t since_us;
        uint8_t reply[16];
    } owed;
    /* A late A406 reply: the firmware started this swap and waits for its
     * A408; the next swap submits it instead of starting another (Linux's
     * dcp_swap_started goes on to A408 whenever the ACK comes). */
    uint32_t open_swap_id;
    uint32_t late_replies;          /* owed replies matched, any time */
    uint32_t late_in_drain;         /* ... by the final drain (no failure) */
    uint32_t late_swaps_reused;     /* open swaps submitted by a later swap */
    uint32_t late_submits_accepted; /* late A408 replies with status 0 */
    uint64_t max_late_us;           /* abandonment to matched reply */
    uint32_t events;                /* item 78: total; ring holds the last */
    struct asi_direct_event timeline[ASI_DIRECT_TIMELINE];
    struct asi_direct_frame_done frame_done[ASI_DIRECT_FRAME_DONE_RING];
    uint32_t frame_done_count, dispatch_source;
    uint64_t start_us;
    uint64_t step_us[ASI_DIRECT_STEP_RUNNING + 1]; /* entry, from start_us */
    uint32_t cpu_writes_refused;
    uint32_t cpu_write_last_offset;
    /* AFK system endpoint (0x20). */
    uint8_t afk_started;
    uint8_t afk_stride_blocks;
    uint32_t afk_messages;
    uint32_t afk_init_ack_missing;
    uint32_t afk_errors;
    int32_t afk_first_error;
    uint64_t afk_first_error_payload;
    uint32_t afk_entries;
    uint32_t afk_last_channel;
    uint32_t afk_last_type;
    /* EPIC on the system endpoint: announces and the powerlog backlight
     * report (the firmware's own panel level on H17G). */
    uint32_t sys_announces;
    uint32_t sys_parse_errors;
    uint16_t powerlog_channel;   /* from the "powerlog-service" announce */
    uint32_t mnits_reports;
    uint32_t last_millinits;
    int64_t last_idac;
    int64_t last_mnits_timestamp;
    const struct asi_direct_report_window *window; /* gate 5d sampling */
    /* Other application endpoints. */
    uint32_t remote_alloc_messages;
    uint32_t foreign_messages;
    uint32_t iomfb_messages_outside_wait;
    /* Buffer service. */
    uint32_t buffers_mapped;
    uint32_t buffer_failures;
    int32_t last_buffer_failure;
    /* One swap submit record at a time (0xe9c H17G, 0xff4 v27.2, 0x1144 v27.3). */
    uint8_t swap_record[ASI_DCP_V27_3_SWAP_SIZE];
    /* Items 88-95: notes for the crash capture. The RTKit runtime acks a
     * syslog line without reading it; the ASC receive wrapper notes
     * SYSLOG_INIT's geometry (DCP's values) and each SYSLOG_LOG index, the
     * AFK drain where each ep 0x20 record sat in our RX ring. Last 8 each,
     * slot = count % 8. */
    uint64_t rx_payload; /* RECV0 of the message being received */
    uint32_t syslog_inits;
    uint32_t syslog_entries;  /* SYSLOG_INIT bits 7:0 */
    uint32_t syslog_msg_size; /* SYSLOG_INIT bits 31:24 */
    uint32_t syslog_logs;
    uint32_t syslog_backwards; /* below the last index, not a step to 0 */
    uint8_t syslog_index[ASI_DIRECT_SYSLOG_LINES];
    uint8_t syslog_back[ASI_DIRECT_SYSLOG_LINES];
    uint32_t afk_rx_offset[ASI_DIRECT_RING_RECORDS]; /* of the queue header */
    uint32_t afk_rx_size[ASI_DIRECT_RING_RECORDS];
    uint32_t afk_rx_channel[ASI_DIRECT_RING_RECORDS];
    uint32_t afk_rx_type[ASI_DIRECT_RING_RECORDS];
    /* Range build (R1-R10, D1-D5). */
    uint32_t live_slots;        /* arena L1 slots a swap has named */
    /* Arena L1 slots whose page tables changed while the display domains were
     * off. Their invalidates run at the next power-up, before the firmware
     * or the pipe can use the DART. */
    uint32_t dark_slots;
    uint32_t dark_unmaps;
    uint32_t dark_flushes;
    uint32_t range_invalidates;
    uint32_t range_refused;
    uint32_t range_last_start;  /* TLB_START/END as written */
    uint32_t range_last_end;
    uint32_t whole_sid0;        /* whole-stream FLUSH_SID(0) issued */
    uint32_t map_batches;       /* map_scanout calls */
    struct asi_direct_dart_snapshot dart_baseline, dart_batch[2], dart_d590,
        dart_crash, dart_collect, dart_burst;
    uint32_t runtime_unmaps[ASI_DIRECT_STREAM_COUNT]; /* D452/D453/D454/D202 */
    /* Rulings E, F: why and where the owner stopped; no DART command, swap
     * or mailbox service after it. */
    uint8_t dart_stopped;      /* ASI_DIRECT_STOP_* */
    uint32_t active_refresh_hz; /* 60 inherited, or 120 after v27.2 ProMotion switch */
    uint64_t last_swap_submit_ticks; /* 24 MHz DCP timebase of last accepted swap */
    uint32_t stop_chunk;       /* range command (1-based), or burst
                                  batch << 8 | flush */
    uint32_t stop_stream, stop_command, stop_elapsed_us;
    struct asi_direct_dart_snapshot dart_stop;
    /* Ruling C: each DCP-driven unmap: stream, phase, order. Phase: map
     * batches done (0-2), 3 after the first swap's D590, + burst batch << 8. */
    uint32_t unmap_seq;
    struct { uint8_t stream; uint16_t phase; uint32_t seq; }
        unmap_log[ASI_DIRECT_UNMAP_LOG];
    uint32_t burst_batch_now;  /* the burst batch running, 0 if none */
    /* H17G hardware cursor overlay plane embedded into swaps. */
    uint8_t cursor_slot;
    uint8_t cursor_slot_valid;
    uint8_t cursor_hw_visible;
    uint8_t cursor_clear_pending;
    uint8_t scaling_mode; /* enum asi_disp_scaling; 0 = IDENTITY default */
    struct asi_dcp_h17g_plane cursor_plane;
    uint32_t restarts_cold;    /* asi_direct_session_restart_cold attempts */
};

/* Range build: fill `snap` from the platform (kind and batch as given). */
void asi_direct_session_dart_snapshot(struct asi_direct_session *session,
                                    struct asi_direct_dart_snapshot *snap,
                                    uint32_t kind, uint32_t batch);

/* Items 88, 92: what the receive wrapper does with an endpoint-2 payload
 * (SYSLOG_INIT, SYSLOG_LOG; other types are ignored), and the AFK drain
 * with each ep 0x20 record it consumes (`afk_entries` counts them). */
void asi_direct_session_note_syslog(struct asi_direct_session *session,
                                  uint64_t payload);
void asi_direct_session_note_rx(struct asi_direct_session *session,
                              uint32_t offset, uint32_t size, uint32_t channel,
                              uint32_t type);

/* Validate config and ops; no hardware access. */
int asi_direct_session_init(struct asi_direct_session *session,
                          const struct asi_direct_session_ops *ops, void *opaque,
                          const struct asi_direct_session_config *config);

/* The whole adoption and IOMFB start. On failure session->step and
 * session->status say where; nothing given to the firmware is released. */
int asi_direct_session_start(struct asi_direct_session *session);

/* After a successful start (or one stopped at config.last_step): handle at
 * most `budget` inbound messages (callbacks, AFK reports, system endpoints).
 * OK when the mailbox ran dry or the budget was used. *handled, if given,
 * counts the messages taken. */
int asi_direct_session_service(struct asi_direct_session *session,
                             uint32_t budget, uint32_t *handled);

/* Linux's H17G display off (iomfb_blank): A406, the clear swap with 0 nits,
 * A408, each call bounded by ASI_DIRECT_SWAP_CALL_US. OK once A408 answered
 * with status 0; the completion is waited for separately. */
int asi_direct_session_blank(struct asi_direct_session *session,
                           struct asi_direct_swap_result *result);

/* Full DCP S2R power-off and warm-restart (Linux PR 1941 dcp_s2r_suspend /
 * dcp_s2r_display_on). Requires ops.s2r_power_down / ops.s2r_power_up. */
int asi_direct_session_s2r_suspend(struct asi_direct_session *session);
int asi_direct_session_s2r_resume(struct asi_direct_session *session);

/*
 * May the D0 check read the display DARTs? ps_sys, ps_fe and ps_cpu are the
 * PMGR power words of the three display domains. A domain that manages itself
 * (AUTO_ENABLE with target f) reads an actual state of 0 whenever its load
 * idles: DISP_CPU does so while the DCP waits for a message, which is how the
 * boot chain leaves it. Such a domain is on. Linux takes the same words for
 * "powered" before it restarts the DCP after hibernation.
 *   ON      all three are on: go on to the roots.
 *   S2R     all three read as s2r_power_down leaves them, and the session
 *           remembers doing that: still ours, s2r_resume brings them back.
 *   REFUSE  anything else: do not touch the DARTs.
 */
enum {
    ASI_DIRECT_RESUME_POWER_ON = 0,
    ASI_DIRECT_RESUME_POWER_S2R = 1,
    ASI_DIRECT_RESUME_POWER_REFUSE = 2,
};
int asi_direct_session_resume_power(const struct asi_direct_session *session,
                                    uint32_t ps_sys, uint32_t ps_fe,
                                    uint32_t ps_cpu);

/* Hibernation (S4) resume, F16. iBoot cold-booted DCP and rebuilt the DART
 * roots; Windows RAM, with our leaf tables and buffers, came back as it was.
 * dart_resume_state reads, through the roots the platform probed now, the
 * root slot of every table the session owns: LIVE when each still names its
 * table (a warm resume: nothing to do), COLD when every one is empty, MIXED
 * otherwise (a foreign entry, or no tables of ours: not ours to decide). */
enum {
    ASI_DIRECT_DART_RESUME_LIVE = 0,
    ASI_DIRECT_DART_RESUME_COLD = 1,
    ASI_DIRECT_DART_RESUME_MIXED = 2,
};
int asi_direct_session_dart_resume_state(
    const struct asi_direct_session *session,
    uint64_t *const roots[ASI_DIRECT_STREAM_COUNT]);

/* Only on COLD (ERR_STATE and no write otherwise): adopt the new roots, put
 * every owned table back under them, release what the old firmware held and
 * start again from RTKit WAKE to A412. On a failure after the roots are
 * adopted the session stays stopped with step/status saying where; tables
 * and buffers stay mapped. The panel is not touched: see
 * asi_direct_owner_cold_restarted. */
int asi_direct_session_restart_cold(
    struct asi_direct_session *session,
    uint64_t *const roots[ASI_DIRECT_STREAM_COUNT]);

/* The first present after a clear: iBoot's scanout as L10R on the primary
 * slot, slots 0..2 updated, black background, and a brightness update to
 * `nits` (1..500). */
int asi_direct_session_present_scanout(struct asi_direct_session *session,
                                     const struct asi_direct_scanout *scanout,
                                     uint32_t nits,
                                     struct asi_direct_swap_result *result);

/* Map a physically contiguous, 16-KiB aligned buffer page for page into the
 * scanout stream (sid 0) at a free arena DVA. The buffer is not ours: it
 * stays mapped for the boot (gate 7 item 41). */
int asi_direct_session_map_scanout(struct asi_direct_session *session,
                                 uint64_t physical, uint64_t length,
                                 uint64_t *iova);

/* Map the persistent hardware cursor buffers into the tail of scanout window 0
 * before POST is presented (consumes zero extra 32 MiB DART windows and does
 * not advance map_batches). */
int asi_direct_session_map_cursor_pages(struct asi_direct_session *session,
                                      uint64_t physical, uint64_t length,
                                      uint64_t *iova);

/* Set or clear the optional H17G hardware cursor overlay plane embedded into
 * subsequent swaps. Pass plane == NULL (or !plane->present) to hide. */
void asi_direct_session_set_cursor_plane(struct asi_direct_session *session,
                                       uint32_t slot,
                                       const struct asi_dcp_h17g_plane *plane);
void asi_direct_session_set_scaling(struct asi_direct_session *session,
                                    uint8_t scaling_mode);

/* Serve the mailbox until D590 names result->swap_id or timeout_us passes.
 * OK when it completed, ERR_STATE when it did not. */
int asi_direct_session_wait_swap(struct asi_direct_session *session,
                               struct asi_direct_swap_result *result,
                               uint64_t timeout_us);

/* ---- Gate record (AppleDisplayDirectSessionV1, REG_BINARY) ---- */

#define ASI_DIRECT_GATE_ARM_B UINT32_C(0x44313342) /* 'D13B': gate 5b */
#define ASI_DIRECT_GATE_ARM_C UINT32_C(0x44313343) /* 'D13C': gate 5c */
#define ASI_DIRECT_GATE_ARM_D UINT32_C(0x44313344) /* 'D13D': gate 5d */
#define ASI_DIRECT_GATE_ARM_G UINT32_C(0x44313347) /* 'D13G': gate 6 */
#define ASI_DIRECT_GATE_ARM_H UINT32_C(0x44313348) /* 'D13H': gate 7 */
#define ASI_DIRECT_GATE_ARM_I UINT32_C(0x44313349) /* 'D13I': gate 8 */
#define ASI_DIRECT_GATE_WATCH_US UINT64_C(2000000)
#define ASI_DIRECT_GATE_BEFORE_BLANK_US UINT64_C(1000000)
#define ASI_DIRECT_GATE_HOLD_US UINT64_C(5000000)
#define ASI_DIRECT_GATE_MAGIC UINT32_C(0x5344384a) /* "J8DS" */
#define ASI_DIRECT_GATE_VERSION 1u
#define ASI_DIRECT_GATE_SYSLOG_MAX 0x2000u
#define ASI_DIRECT_GATE_FIXED_SIZE 0x400u
#define ASI_DIRECT_GATE_RECORD_MAX \
    (ASI_DIRECT_GATE_FIXED_SIZE + ASI_DIRECT_GATE_SYSLOG_MAX)

enum asi_direct_gate_platform_status {
    ASI_DIRECT_GATE_OK = 0,
    ASI_DIRECT_GATE_ERR_PROBE = -360,     /* the read-only probe was not clean */
    ASI_DIRECT_GATE_ERR_MAP = -361,       /* a window or root table not mapped */
    ASI_DIRECT_GATE_ERR_ATTACH = -362,    /* T8110 attach refused a stream */
    ASI_DIRECT_GATE_ERR_ROOT_MOVED = -363,/* TTBR root differs from the probe */
    ASI_DIRECT_GATE_ERR_OS_RAM = -364,    /* a root table inside OS RAM */
    ASI_DIRECT_GATE_ERR_MEMORY = -365,    /* pool for the session itself */
    ASI_DIRECT_GATE_ERR_INIT = -366,      /* asi_direct_session_init refused */
};

struct asi_direct_gate_stream {
    int32_t attach_status;
    uint32_t tcr;
    uint32_t ttbr;
    uint8_t pa_width;
    uint64_t root_physical;
    uint32_t invalidations;
    uint32_t invalidate_failures;
};

/* What the platform knows beyond the session core. */
struct asi_direct_gate {
    uint32_t arm;              /* ASI_DIRECT_GATE_ARM_B / _C */
    int32_t platform_status;   /* asi_direct_gate_platform_status */
    int32_t probe_status;      /* asi_direct_probe_result.status */
    uint32_t probe_cpu_control;
    uint32_t probe_i2a_control;
    uint32_t probe_a2i_control;
    struct asi_direct_gate_stream streams[ASI_DIRECT_STREAM_COUNT];
    uint32_t allocations;      /* page allocations kept for the boot */
    uint64_t allocated_bytes;
    uint32_t tables;           /* DART tables allocated */
    int32_t start_status;      /* asi_direct_session_start() */
    int32_t service_status;
    uint32_t service_rounds;
    uint32_t service_messages;
    uint64_t gate_us;          /* whole gate, wall time */
    /* Gate 5d. */
    struct {
        uint8_t ran;
        int32_t status;
        struct asi_direct_scanout scanout;
        uint32_t nits_before;     /* last D300 before the blank, 0 if none */
        uint32_t restore_nits;
        uint32_t hold_reports;    /* D300 reports while blank */
        uint32_t hold_min_nits;
        uint32_t hold_last_nits;
        uint32_t after_reports;   /* D300 reports after the restore */
        uint32_t nits_after;
        /* Powerlog mNits reports (systemep.c), the H17G backlight. */
        uint32_t millinits_before;
        uint32_t hold_mnits_reports;
        uint32_t hold_min_millinits;
        uint32_t after_mnits_reports;
        uint32_t after_last_millinits;
        struct asi_direct_swap_result blank;
        struct asi_direct_swap_result restore;
    } sleep;
    uint32_t syslog_length;
    uint8_t syslog[ASI_DIRECT_GATE_SYSLOG_MAX];
};

/* Serialize the gate and the session's record into `out`. Returns the byte
 * count, or 0 if `capacity` is too small (never a truncated record).
 * `session` may be NULL when the gate stopped before the session existed. */
size_t asi_direct_gate_record(const struct asi_direct_gate *gate,
                            const struct asi_direct_session *session,
                            uint8_t *out, size_t capacity);

/* Adoption precondition from this boot's read-only probe (gate failure
 * model item 2): probe armed and OK, DCP CPU running, mailbox empty both
 * ways, streams 0, 16 and 23 each attached and walked with nothing in OS
 * RAM. On success root_physical[] (session stream order) holds each
 * stream's root for the TTBR re-check. ASI_DIRECT_GATE_OK or _ERR_PROBE. */
int asi_direct_gate_check_probe(const struct asi_direct_probe_result *probe,
                              uint64_t root_physical[ASI_DIRECT_STREAM_COUNT]);
int asi_direct_gate_check_probe_ex(const struct asi_dcp_board_config *board,
                                 const struct asi_direct_probe_result *probe,
                                 uint64_t root_physical[ASI_DIRECT_STREAM_COUNT]);

/* Serve the mailbox for `duration_us` (pump between rounds), counting into
 * gate->service_*. Stops early on a service error. */
int asi_direct_gate_observe(struct asi_direct_session *session,
                          struct asi_direct_gate *gate, uint64_t duration_us);

/* Gate 5d after a successful start (failure model items 16-25): watch 1 s,
 * blank, wait for its completion, hold 5 s, restore `scanout` with the
 * brightness reported before the blank, wait, watch 2 s. Fills gate->sleep;
 * stops issuing swaps after the first failure. */
int asi_direct_gate_screen_sleep(struct asi_direct_session *session,
                               struct asi_direct_gate *gate,
                               const struct asi_direct_scanout *scanout);

/* ---- Gate 6: the panel owner (failure model items 26-36) ---- */

#define ASI_DIRECT_OWNER_MAGIC UINT32_C(0x4f44384a) /* "J8DO" */
#define ASI_DIRECT_OWNER_VERSION 7u /* smoothness: waits, D590, correlated gaps */
#define ASI_DIRECT_OWNER_RECORD_SIZE 0x1700u

/* Gate 8 (failure model items 55-67): two scanout buffers, flipped with
 * swaps and paced by D590. Surfaces, swaps and damage only: the pixels are
 * the caller's. */
#define ASI_DIRECT_FLIP_BUFFERS 2u
#define ASI_DIRECT_FLIP_WAIT_US UINT64_C(40000) /* item 56 */
#define ASI_DIRECT_FLIP_WAIT_BUCKETS 41u /* 0..39 ms; bucket 40 is >=40 ms */
#define ASI_DIRECT_NOMINAL_FRAME_US 16667u /* 60 Hz, not minimum/idle refresh */

struct asi_direct_rect {
    int32_t left, top, right, bottom; /* right/bottom exclusive */
};

struct asi_direct_flip {
    uint8_t enabled;
    uint8_t in_flight;       /* a flip to `target` is submitted, no D590 yet */
    uint8_t drawing;         /* between begin and commit */
    uint8_t draw_front;      /* panel off: this draw goes to the front */
    uint32_t front;          /* buffer the DCP shows (after in_flight: target) */
    uint32_t target;
    uint32_t back;           /* handed out by begin */
    struct asi_direct_scanout buffer[ASI_DIRECT_FLIP_BUFFERS];
    uint64_t physical[ASI_DIRECT_FLIP_BUFFERS];
    /* Item 57: what each buffer lacks against the newest frame (a bounding
     * box; empty when right <= left). Every frame's damage is added to both;
     * a draw copies its buffer's region from the full source and clears it. */
    struct asi_direct_rect lacks[ASI_DIRECT_FLIP_BUFFERS];
    struct asi_direct_swap_result pending;
    int32_t enable_status;
    uint32_t flips, completed, waits, wait_timeouts, failures;
    uint32_t front_draws, draws, copy_failures;
    uint64_t copied_pixels;
    /* Item 71: after a failed flip, wait or a dirty channel, no more swaps;
     * presents draw into the buffer on the panel. */
    uint8_t degraded;
    uint64_t max_wait_us, last_complete_us;
    /* Item 73: degraded draws go to the front; a late-accepted flip may
     * have put the other buffer on the panel, so the front is presented
     * once more (a resync) before drawing into it. */
    uint32_t resyncs;
    uint32_t wait_histogram[ASI_DIRECT_FLIP_WAIT_BUCKETS];
    uint32_t waits_over_nominal_frame;
};

struct asi_direct_owner {
    /* Range build, item 6 (B1-B9): the burst switch and its progress. */
    uint8_t burst_enabled;      /* DcpBurstEnable consumed at arm time */
    uint8_t burst_quiet;        /* flips stopped and nothing pending, proven */
    uint32_t burst_controls;    /* exchange-only calls completed (of 5) */
    uint32_t burst_batches;     /* batches completed */
    int32_t burst_latched;      /* first failure; 0 while none */
    int32_t burst_last;         /* last batch's result */
    uint32_t burst_refusals;    /* every refused escape call */
    uint32_t burst_caller_refusals[5]; /* by enum asi_direct_caller (0 unused) */
    uint8_t panel_on;
    uint32_t d3_requests, d0_requests, redundant_requests;
    uint32_t blanks, restores, blank_failures, restore_failures;
    uint32_t saved_nits;        /* level before the last blank */
    int32_t last_status;
    uint64_t last_change_us;    /* session clock of the last accepted swap */
    uint64_t max_service_gap_us;/* the platform's longest service gap */
    struct asi_direct_scanout scanout;
    struct asi_direct_report_window off_window, on_window;
    /* Gate 7: Windows' own framebuffer on the panel, and brightness. */
    uint8_t surface_attached;
    struct asi_direct_scanout surface;
    uint64_t surface_physical;
    int32_t attach_status;
    struct asi_direct_swap_result attach;
    uint32_t brightness_sets, brightness_deferred, brightness_failures;
    uint32_t last_brightness_nits;
    int32_t last_brightness_status;
    /* Gate 8. */
    struct asi_direct_flip flip;
    /* Item 71: the first swap that failed, whatever asked for it. */
    uint32_t first_failure_kind; /* ASI_DIRECT_FAILURE_* */
    uint64_t first_failure_us;
    struct asi_direct_swap_result first_failure;
    /* Item 73: session->late_submits_accepted when the owner last knew what
     * the panel shows. A late-accepted A408 (a blank, a restore, a flip)
     * changed it behind the owner's back: no request is redundant then. */
    uint32_t late_seen;
    /* Check 3 (item 79): the platform's service-thread measurements. The
     * service gap includes waiting for the owner lock, which every swap
     * holds for its whole wait; these split it. */
    uint32_t max_lock_wait_us;    /* waiting for the owner lock */
    uint32_t max_sched_late_us;   /* woke this long after its period */
    uint32_t max_record_write_us; /* registry write (+ flush) */
    uint32_t record_writes;
    uint64_t record_write_total_us;
    uint64_t gap_at_us;
    uint32_t gap_prior_service_us, gap_prior_record_us;
    uint32_t gap_sched_late_us, gap_lock_wait_us;
    uint32_t collect_sequence;
};

#define ASI_DIRECT_FAILURE_NONE 0u
#define ASI_DIRECT_FAILURE_FLIP 1u
#define ASI_DIRECT_FAILURE_BRIGHTNESS 2u
#define ASI_DIRECT_FAILURE_POWER 3u
#define ASI_DIRECT_FAILURE_ATTACH 4u
#define ASI_DIRECT_FAILURE_WAIT 5u
/* Range build: the reason the owner stopped (session dart_stopped). */
#define ASI_DIRECT_STOP_TIMEOUT 1u
#define ASI_DIRECT_STOP_MOVED 2u
/* The platform's invalidate ops return this when the 2000-us bound passed. */
#define ASI_DIRECT_INVALIDATE_TIMEOUT (-2)

/* After a successful start: the panel is on, showing iBoot's scanout. The
 * last cycle's swaps and reports go to gate->sleep. */
int asi_direct_owner_init(struct asi_direct_owner *owner,
                        struct asi_direct_session *session,
                        struct asi_direct_gate *gate,
                        const struct asi_direct_scanout *scanout);

/* Windows' monitor power for the internal panel: on = D0, off = D3. A
 * request for the current state sends nothing (item 30); the state changes
 * only after the firmware accepted the swap (item 32). */
int asi_direct_owner_panel_power(struct asi_direct_owner *owner,
                               struct asi_direct_session *session,
                               struct asi_direct_gate *gate, int on);

/* After asi_direct_session_restart_cold: the owner's view of the panel made
 * true again. The cold panel shows nothing of ours, so the owner counts it
 * off; a flip in flight before the image is taken as landed (its buffer
 * holds the newest frame); `boot`, if given, is the scanout iBoot put up
 * this time (C18). Returns 1 when the panel was on before, and the caller
 * turns it on again through whichever path owns scanout (owner or
 * external), 0 when it was off, or an error. Sends nothing. */
int asi_direct_owner_cold_restarted(struct asi_direct_owner *owner,
                                    struct asi_direct_session *session,
                                    const struct asi_direct_scanout *boot);

/* Gate 7: map Windows' framebuffer (the POST framebuffer dxgkrnl handed
 * over) into sid 0 and show it, BGRA8, in place of iBoot's scanout. While
 * the panel is off it is only remembered (item 38); on any failure iBoot's
 * scanout stays (item 37). */
int asi_direct_owner_attach_surface(struct asi_direct_owner *owner,
                                  struct asi_direct_session *session,
                                  struct asi_direct_gate *gate,
                                  uint64_t physical, uint32_t width,
                                  uint32_t height, uint32_t stride);

/* Gate 8 (items 69, 70): attach with a back buffer. Maps Windows'
 * framebuffer and the back buffer (same geometry, `back_length` bytes), each
 * at its own DART window, BEFORE the first swap that shows either; then
 * presents Windows' framebuffer as gate 7 does. If the back buffer cannot be
 * mapped, flips stay off and the attach goes on (item 61). back_physical 0 =
 * gate 7's attach. */
int asi_direct_owner_attach_surfaces(struct asi_direct_owner *owner,
                                   struct asi_direct_session *session,
                                   struct asi_direct_gate *gate,
                                   uint64_t physical, uint64_t back_physical,
                                   uint64_t back_length, uint32_t width,
                                   uint32_t height, uint32_t stride);

/* Gate 7: a brightness level from Windows, clamped to 1..500 nits (item 39).
 * Panel on: a present of the current surface with that level; panel off:
 * remembered for the next restore (item 38). */
int asi_direct_owner_set_brightness(struct asi_direct_owner *owner,
                                  struct asi_direct_session *session,
                                  struct asi_direct_gate *gate, uint32_t nits);

/* Gate 8, host replays only: maps the back buffer AFTER the attach, i.e.
 * while the DCP may scan buffer 0 -- the boot-77 sequence. Drivers use
 * asi_direct_owner_attach_surfaces (items 69, 70). The second scanout buffer
 * (physical, `length` bytes, the same
 * geometry as the attached surface) becomes buffer 1; buffer 0 is the
 * attached Windows framebuffer, shown now. Needs an attached surface. The
 * back buffer starts empty, so the first draw is the whole screen (item 57).
 * On failure flips stay off and gate 7 behaviour stays (item 61). */
int asi_direct_owner_flip_enable(struct asi_direct_owner *owner,
                               struct asi_direct_session *session,
                               uint64_t back_physical, uint64_t length);

/* Gate 8: a new frame changed `damage` (clipped; NULL = the whole screen).
 * Records it against both buffers, then waits (servicing the mailbox, item
 * 62) for the previous flip's D590 for up to ASI_DIRECT_FLIP_WAIT_US. On
 * timeout returns ASI_DIRECT_SESSION_ERR_BUSY: the frame is skipped, its
 * damage stays recorded (item 56). Otherwise *index is the buffer to draw
 * into and *copy the region of it to copy from the caller's full source
 * (*copy_valid = 0: nothing). While the panel is off *index is the front
 * and nothing is flipped (item 59). */
int asi_direct_owner_flip_begin(struct asi_direct_owner *owner,
                              struct asi_direct_session *session,
                              const struct asi_direct_rect *damage,
                              uint32_t *index, struct asi_direct_rect *copy,
                              int *copy_valid);

/* Gate 8: the caller copied *copy into the buffer begin returned (`drawn`
 * = 0 if the copy failed: the region stays owed). Flips it in, unless the
 * panel is off. */
int asi_direct_owner_flip_commit(struct asi_direct_owner *owner,
                               struct asi_direct_session *session, int drawn);

/* Gate 8: wait for an in-flight flip (items 60 and 66). Brightness, panel
 * power and stop call it before their own swaps. */
int asi_direct_owner_flip_settle(struct asi_direct_owner *owner,
                               struct asi_direct_session *session);

/* Gate 8: show buffer 0 again and stop flipping (item 66). */
int asi_direct_owner_flip_disable(struct asi_direct_owner *owner,
                                struct asi_direct_session *session);

/* Range build, item 6: the burst, one call per step, under the owner lock.
 * io is one fixed ASI_DIRECT_BURST_IO_SIZE buffer, little endian:
 *   in  00 magic "J8BU", version 1, number, mode
 *   out 10 result (s32), flip in flight, pending (bit 0 owed call, bit 1
 *       open swap, bit 2 channel dirty), flushes issued now, controls done,
 *       batches done, latched (s32), swap id, t10us, D590 seen;
 *       40 the DART snapshot after the step (17 words)
 * Modes: QUIET stops flips (gate 8) and proves nothing is pending; CONTROL n
 * (1..5) is the exchange alone; BATCH n (1..60) is 17 whole-stream
 * FLUSH_SID(0), as before this build, then the exchange; COLLECT takes a
 * snapshot. The exchange re-presents the shown buffer (A406, A408, wait
 * for D590). Inert (ERR_OFF) unless the switch was armed. Out of order,
 * after a crash, after a failed step (latched) or past 60: refused. */
#define ASI_DIRECT_BURST_MAGIC UINT32_C(0x5542384a) /* "J8BU" */
#define ASI_DIRECT_BURST_VERSION 1u
#define ASI_DIRECT_BURST_IO_SIZE 0x90u
#define ASI_DIRECT_BURST_MODE_QUIET 1u
#define ASI_DIRECT_BURST_MODE_CONTROL 2u
#define ASI_DIRECT_BURST_MODE_BATCH 3u
#define ASI_DIRECT_BURST_MODE_COLLECT 4u
#define ASI_DIRECT_BURST_CONTROLS 5u
#define ASI_DIRECT_BURST_MAX 60u
#define ASI_DIRECT_BURST_FLUSHES 17u
#define ASI_DIRECT_BURST_WAIT_US 100000u
enum asi_direct_burst_status {
    ASI_DIRECT_BURST_OK = 0,
    ASI_DIRECT_BURST_ERR_OFF = -501,      /* switch not armed: inert */
    ASI_DIRECT_BURST_ERR_INPUT = -502,    /* magic, version or mode */
    ASI_DIRECT_BURST_ERR_ORDER = -503,    /* not the next step */
    ASI_DIRECT_BURST_ERR_LATCHED = -504,  /* an earlier step failed */
    ASI_DIRECT_BURST_ERR_CRASHED = -505,
    ASI_DIRECT_BURST_ERR_NOT_QUIET = -506,
    ASI_DIRECT_BURST_ERR_EXCHANGE = -507, /* a batch's exchange failed */
    ASI_DIRECT_BURST_ERR_FLUSH = -508,
    ASI_DIRECT_BURST_ERR_DONE = -509,     /* 60 batches done */
    ASI_DIRECT_BURST_ERR_ADMIN = -510,    /* platform: caller not admin */
    ASI_DIRECT_BURST_ERR_VOID = -511,     /* a control exchange failed */
    ASI_DIRECT_BURST_ERR_TIMEOUT = -512,  /* an invalidate timed out: stopped */
    ASI_DIRECT_BURST_ERR_MOVED = -513     /* the DART record left baseline */
};
/* Ruling 02:06: the platform's token check, as a value the core judges.
 * Fails closed: only ADMIN proceeds; every other value is refused (-510)
 * and counted. */
enum asi_direct_caller {
    ASI_DIRECT_CALLER_ADMIN = 0,
    ASI_DIRECT_CALLER_NOT_ADMIN = 1,
    ASI_DIRECT_CALLER_NO_TOKEN = 2,
    ASI_DIRECT_CALLER_LOW_LEVEL = 3, /* impersonation below SecurityImpersonation */
    ASI_DIRECT_CALLER_ERROR = 4,     /* the query could not be made */
    ASI_DIRECT_CALLERS = 5
};
int asi_direct_owner_burst(struct asi_direct_owner *owner,
                         struct asi_direct_session *session, uint32_t caller,
                         uint8_t *io, size_t size);

/* "J8DO" v7, ASI_DIRECT_OWNER_RECORD_SIZE bytes; 0 if capacity is short.
 * session may be NULL (no v5 session fields then). */
size_t asi_direct_owner_record(const struct asi_direct_owner *owner,
                             const struct asi_direct_gate *gate,
                             const struct asi_direct_session *session,
                             uint8_t *out, size_t capacity);

/* ---- DCP crashlog capture (failure model items 74-76) ---- */

#define ASI_DIRECT_GATE_ARM_L UINT32_C(0x4431334c) /* 'D13L': dump, no adoption */
#define ASI_DIRECT_CRASHLOG_MAGIC UINT32_C(0x4c43384a) /* "J8CL" */
/* v1 (0.8.3.0, 0.8.4.0): 0x80 header. v2 (1bc038d only): 0x100, legacy DART
 * registers. v3: 0x180, the v2.4 DART exception records and the tail. */
#define ASI_DIRECT_CRASHLOG_VERSION 3u
#define ASI_DIRECT_CRASHLOG_HEADER 0x180u
#define ASI_DIRECT_CRASHLOG_MAX 0x40000u
/* Where the J813 firmware keeps it (boots 77, 83, 85, 109). */
#define ASI_DIRECT_CRASHLOG_IOVA UINT64_C(0x100070c4000)
#define ASI_DIRECT_CRASHLOG_SIZE 0x16000u
#define ASI_DIRECT_CRASHLOG_CLHE UINT32_C(0x434c4845) /* 'CLHE', rtkit-crashlog.c */
#define ASI_DIRECT_CRASHLOG_SOURCE_DUMP 1u  /* arm 'D13L' */
#define ASI_DIRECT_CRASHLOG_SOURCE_CRASH 2u /* the owner saw the crash */

struct asi_direct_crashlog_where {
    uint64_t iova, size;
    uint64_t physical;           /* of iova; the range is contiguous */
    uint64_t run_iova, run_length;
};

/* Item 74: [iova, iova + size) wholly inside one walked sid-23 run of this
 * boot's probe, and that run not OS RAM. ASI_DIRECT_OK, or ERR_ARGUMENT (size
 * 0, over ASI_DIRECT_CRASHLOG_MAX, overflow, not 4-KiB aligned), ERR_INCOMPLETE
 * (sid 23 not walked), ERR_NOT_FOUND (no single run covers it),
 * ERR_TABLE_IN_OS_RAM (the run is OS RAM). Nothing is mapped here. */
int asi_direct_crashlog_locate(const struct asi_direct_probe_result *probe,
                             uint64_t iova, uint64_t size,
                             struct asi_direct_crashlog_where *where);
int asi_direct_crashlog_locate_ex(const struct asi_dcp_board_config *board,
                                const struct asi_direct_probe_result *probe,
                                uint64_t iova, uint64_t size,
                                struct asi_direct_crashlog_where *where);

/* Items 80-82: the J813 firmware (boot 109) wraps its RTKit logs in a 'CLGH'
 * container (bytes "HGLC"): {tag, version, size, name, entry count}, then
 * 24-byte entries {tag, 3 words, offset, length} from +20, offsets relative
 * to the container's own start. An entry holds a container or a 'CLHE' log. */
#define ASI_DIRECT_CRASHLOG_CLGH UINT32_C(0x434c4748) /* 'CLGH' */
#define ASI_DIRECT_CRASHLOG_CLGH_HEADER 20u
#define ASI_DIRECT_CRASHLOG_CLGH_ENTRY 24u
#define ASI_DIRECT_CRASHLOG_CLGH_MAX_ENTRIES 16u /* in one container */
#define ASI_DIRECT_CRASHLOG_CLGH_MAX_TOTAL 64u   /* in the whole tree */
#define ASI_DIRECT_CRASHLOG_CLGH_MAX_DEPTH 3u    /* containers, top included */
#define ASI_DIRECT_CRASHLOG_LAYOUT_NONE 0u
#define ASI_DIRECT_CRASHLOG_LAYOUT_CLHE 1u /* a bare log at offset 0 */
#define ASI_DIRECT_CRASHLOG_LAYOUT_CLGH 2u /* a container at offset 0 */

/* Bytes worth keeping of a captured crashlog (items 76, 83), never more than
 * captured: a bare 'CLHE' log's header.size (at least 0x20); a 'CLGH'
 * container's size when it covers its own header and entry table; else all
 * of it. */
uint32_t asi_direct_crashlog_used(const uint8_t *data, uint32_t captured);

/* Item 76: Linux rtkit-crashlog.c / m1n1 crash.py layout. A 0x20-byte
 * header {'CLHE', version, size, flags, 16 bytes}, then sections {fourcc,
 * u32, flags, len (with this 16-byte header)} until a 'CLHE' footer. */
#define ASI_DIRECT_CRASHLOG_HAS_FOOTER 0x01u
#define ASI_DIRECT_CRASHLOG_HAS_CSTR 0x02u
#define ASI_DIRECT_CRASHLOG_HAS_CVER 0x04u
#define ASI_DIRECT_CRASHLOG_HAS_CTIM 0x08u
#define ASI_DIRECT_CRASHLOG_HAS_CMBX 0x10u
#define ASI_DIRECT_CRASHLOG_HAS_CRG8 0x20u
#define ASI_DIRECT_CRASHLOG_HAS_CCST 0x40u  /* a call stack */
#define ASI_DIRECT_CRASHLOG_HAS_OTHER 0x80u /* a container entry of neither kind */
struct asi_direct_crashlog_shape {
    uint32_t size;      /* header.size, or the top container's size */
    uint32_t sections;  /* before the footers, every log */
    uint32_t flags;     /* ASI_DIRECT_CRASHLOG_HAS_*, every log */
    uint32_t layout;    /* ASI_DIRECT_CRASHLOG_LAYOUT_* */
    uint32_t logs;      /* 'CLHE' logs that parsed */
    uint32_t version;   /* of the header at offset 0 */
    uint32_t entries;   /* container entries visited */
    uint32_t depth;     /* containers deep, the top one included */
};
/* A bare log (item 76): ASI_DIRECT_OK when it parses (a header, every section
 * inside header.size, a footer or the exact end) and has a Cstr or Crg8
 * section; ASI_DIRECT_ERR_SIZE when a size overruns; ASI_DIRECT_ERR_INCOMPLETE
 * when it parses but says nothing.
 * A container (items 81, 82): ERR_SIZE (a size or an entry out of bounds, a
 * nested log's size wrong), ERR_COUNT (over 16 entries, or 64 in all),
 * ERR_AMBIGUOUS (entries overlap), ERR_UNSUPPORTED (over 3 deep),
 * ERR_INCOMPLETE (a nested log without a footer equal to its header at
 * size - 0x20, or no Cstr/Crg8 anywhere). The first error ends the walk.
 * ASI_DIRECT_ERR_WIRE: neither header at offset 0. */
int asi_direct_crashlog_parse(const uint8_t *data, uint32_t length,
                            struct asi_direct_crashlog_shape *shape);

/* SHA-256 (FIPS 180-4), for the record's integrity check. */
void asi_direct_sha256(const uint8_t *data, size_t length, uint8_t digest[32]);

/* Item 86: the display DARTs' error registers at capture time, read-only.
 * Both are T8110-class v2.4 (PARAMS3 0x2a2a0204, 32 sids). Linux e50ba38
 * drivers/iommu/apple-dart.c: v2.2 and later latch a fault in the exception
 * bitmap (+0x4000, one bit per sid, write-1-to-clear) and the sid's record
 * (+0x8000 + 0x40 * sid: status, address); v2.3 adds BLOCK_ERROR; older
 * DARTs use ERROR/ERROR_ADDR (:148-180, :3794-3954). Never written. */
#define ASI_DIRECT_CRASHLOG_DART_DISP0 0u /* 0x286300000: sids 0, 16 */
#define ASI_DIRECT_CRASHLOG_DART_DCP 1u   /* 0x286340000: sid 23 */
#define ASI_DIRECT_CRASHLOG_DARTS 2u
#define ASI_DIRECT_CRASHLOG_DART_SIDS 2u   /* records read per DART */
#define ASI_DIRECT_DART_PARAMS3 0x008u      /* version in bits 15:0 */
#define ASI_DIRECT_DART_ERROR 0x100u         /* bit 31 flag, 27:20 sid */
#define ASI_DIRECT_DART_ERROR_MASK 0x104u
#define ASI_DIRECT_DART_ERROR_ADDR_LO 0x170u /* below v2.2 only */
#define ASI_DIRECT_DART_ERROR_ADDR_HI 0x174u
#define ASI_DIRECT_DART_ERROR_STREAMS 0x1c0u /* sids 0-31 */
#define ASI_DIRECT_DART_BLOCK_ERROR 0x704u   /* v2.3 and later */
#define ASI_DIRECT_DART_EXCEPTION 0x4000u    /* v2.2+: sids 0-31 bitmap */
#define ASI_DIRECT_DART_ERR_SID(sid) (0x8000u + 0x40u * (sid))
#define ASI_DIRECT_DART_ERR_SID_STATUS 0x0u  /* 3:0 code, 13:12 level, 8 write */
#define ASI_DIRECT_DART_ERR_SID_ADDR_LO 0x8u
#define ASI_DIRECT_DART_ERR_SID_ADDR_HI 0xcu
#define ASI_DIRECT_DART_NO_SID UINT32_MAX
struct asi_direct_crashlog_dart_sid {
    uint32_t sid; /* ASI_DIRECT_DART_NO_SID: slot unused */
    uint32_t status, addr_lo, addr_hi;
};
struct asi_direct_crashlog_dart {
    int32_t status; /* ASI_DIRECT_OK when read; else why not */
    uint32_t params3;
    uint32_t error, error_mask, streams;
    uint32_t block_error;      /* v2.3+ */
    uint32_t exceptions;       /* v2.2+: word 0 of the bitmap */
    uint32_t addr_lo, addr_hi; /* below v2.2 */
    struct asi_direct_crashlog_dart_sid sid[ASI_DIRECT_CRASHLOG_DART_SIDS];
};
/* Items 88-95: the owner's tail, ASI_DIRECT_CRASHLOG_TAIL_SIZE bytes, little
 * endian. Every window is ours: a fixed length clipped to our own buffer.
 *   000 syslog: status (s32: OK; ERR_WIRE no SYSLOG_INIT seen, so lines
 *       cannot be placed; ERR_UNSUPPORTED firmware-placed buffer, no CPU
 *       view; ERR_INCOMPLETE no session), our buffer's bytes, INITs, entries
 *       and msg_size (DCP's), LOGs, backwards steps, lines kept
 *   020 8 lines, oldest first, 0x140 each: index, LOG number (1-based),
 *       offset (idx * (0x20 + msg_size); UINT32_MAX if not placed), bytes
 *       saved, flags (ASI_DIRECT_SYSLOG_LINE_*); +20 the window (0x120)
 *   a20 ep 0x20 RX ring: status (s32: OK; ERR_INCOMPLETE not started),
 *       ring bytes (ours, latched at INIT_RX), stride, rptr and wptr as the
 *       ring header holds them now, records drained, records kept, unread
 *       window offset (rptr) and bytes, wrap window (offset 0) bytes
 *   a60 8 records, oldest first, 0x120 each: offset of the queue header,
 *       drain number (1-based), size, channel, type as drained, bytes
 *       saved; +20 the window (0x100)
 *  1360 unread window at rptr (0x200); 1560 wrap window at 0 (0x200),
 *       taken only when DCP's wptr is below our rptr. */
#define ASI_DIRECT_CRASHLOG_LINE_WINDOW 0x120u   /* 0x20 + the largest msg_size */
#define ASI_DIRECT_CRASHLOG_RECORD_WINDOW 0x100u
#define ASI_DIRECT_CRASHLOG_UNREAD_WINDOW 0x200u
#define ASI_DIRECT_CRASHLOG_TAIL_SIZE 0x1760u
#define ASI_DIRECT_SYSLOG_LINE_OUTSIDE 0x1u      /* starts past our buffer */
#define ASI_DIRECT_SYSLOG_LINE_REUSED 0x2u       /* DCP's ring wrapped since */
#define ASI_DIRECT_SYSLOG_LINE_PAST_ENTRIES 0x4u /* index >= DCP's entries */
#define ASI_DIRECT_SYSLOG_LINE_BACKWARDS 0x8u    /* below the one before */

/* Build the tail from the session's notes and our own buffers. Call it
 * where nothing else runs on the session (the owner lock). 0 if capacity is
 * short or session is NULL. */
size_t asi_direct_crashlog_tail(const struct asi_direct_session *session,
                              uint8_t *out, size_t capacity);

/* What the platform measured beside the bytes: the second read (item 84),
 * the DARTs (item 86) and the owner's tail (items 88-95; NULL for a dump). */
struct asi_direct_crashlog_extra {
    uint32_t compared;       /* bytes read a second time and compared */
    uint32_t mismatches;     /* 32-bit words that differed */
    uint32_t first_mismatch; /* offset of the first */
    struct asi_direct_crashlog_dart dart[ASI_DIRECT_CRASHLOG_DARTS];
    const uint8_t *tail;     /* asi_direct_crashlog_tail's output, or NULL */
    uint32_t tail_size;      /* ASI_DIRECT_CRASHLOG_TAIL_SIZE, or 0 */
};

/* AppleDisplayDirectCrashlogV1 (the value name), record version 2, little
 * endian:
 *   00 magic "J8CL", version, total size, locate status (s32)
 *   10 source, requested size; 18 iova; 20 physical; 28 run iova;
 *   30 run length; 38 kept bytes, crash ms
 *   40 parse status (s32), sections, shape flags | captured << 31,
 *      top size; 50 SHA-256 of the kept bytes (32)
 *   70 layout, logs, top version, entries
 *   80 depth, bytes compared, words that differed, first differing offset
 *   90 disp0 DART, 0x48: status (s32), PARAMS3, ERROR, ERROR_MASK,
 *      ERROR_STREAMS, BLOCK_ERROR, EXCEPTION word 0, ERROR_ADDR_LO/HI, then
 *      2 x {sid, STATUS, ADDR_LO, ADDR_HI} at +0x24; d8 the DCP DART, the
 *      same; 120 tail bytes (0 or ASI_DIRECT_CRASHLOG_TAIL_SIZE); ..17f zero
 *  180 the kept bytes (asi_direct_crashlog_used of the `read` bytes), then
 *      the tail (items 88-95)
 * "Captured" only when the bytes were read, parse, and the second read of
 * all of them matched. extra NULL: no second read, DARTs "not read"
 * (ERR_INCOMPLETE), no tail. 0 if capacity is short, read is over the
 * maximum or the tail size is not 0 or the tail's. */
size_t asi_direct_crashlog_record(int32_t status, uint32_t source,
                                const struct asi_direct_crashlog_where *where,
                                uint32_t crash_ms, const uint8_t *data,
                                uint32_t read,
                                const struct asi_direct_crashlog_extra *extra,
                                uint8_t *out, size_t capacity);

/* Copy the syslog buffer the firmware writes into, if we allocated it
 * (a firmware-placed syslog is not mapped for the CPU). */
void asi_direct_gate_snapshot_syslog(struct asi_direct_gate *gate,
                                   const struct asi_direct_session *session);

#endif
