/* SPDX-License-Identifier: MIT
 *
 * agx16 session: the hardware-validated G16 (T8132 / M4) 25G83 bring-up sequence (prepare host
 * objects, publish the stopped UAT epoch, boot, InitData to READY, register the scheduling context,
 * run a compute job) over a small platform interface, so aura and a Windows kernel driver share it.
 * Port of tools/gpu_initdata_probe.py (itself aurora-silicon/linux g16/boot.rs, uat.rs, channel.rs,
 * engine.rs; GPL-2.0-only OR MIT, used under MIT).
 */
#ifndef AGX16_SESSION_H
#define AGX16_SESSION_H

#include "agx16.h"

#ifdef __cplusplus
extern "C" {
#endif

struct agx16_platform_ops {
   uint32_t (*rd32)(void *ctx, uint64_t pa);           /* GPU MMIO */
   void (*wr32)(void *ctx, uint64_t pa, uint32_t value);
   uint64_t (*rd64)(void *ctx, uint64_t pa);
   void (*wr64)(void *ctx, uint64_t pa, uint64_t value);
   /* Zeroed, 16 KiB aligned RAM the GPU can reach (not necessarily contiguous between calls). */
   int (*alloc)(void *ctx, uint64_t bytes, uint64_t *pa, uint8_t **cpu);
   uint8_t *(*ram)(void *ctx, uint64_t pa, uint64_t bytes); /* CPU view of a reserved RAM range */
   void (*clean)(void *ctx, void *cpu, uint64_t bytes);     /* write back to the point of coherency */
   void (*invalidate)(void *ctx, void *cpu, uint64_t bytes);/* before reading what the GPU wrote */
   void (*udelay)(void *ctx, uint32_t usec);
   uint64_t (*now_us)(void *ctx);
   /* RUN, RTKit HELLO/EPMAP/power and the inherited EP1 crash buffer; then start EP 0x20/0x21.
    * Leave fw_boot, send and recv NULL to use agx16's own RTKit client (agx16_rtkit.c) over
    * rd32/wr32/rd64/wr64 at regions.asc. */
   int (*fw_boot)(void *ctx);
   int (*send)(void *ctx, uint8_t ep, uint64_t msg);
   int (*recv)(void *ctx, uint8_t *ep, uint64_t *msg); /* 1: message, 0: none, <0: crashed */
   void (*log)(void *ctx, const char *msg);
   /* Give back what alloc returned (the same pa, cpu and bytes), once the GPU can no longer
    * reach it. NULL: memory is never given back (it lasts until reboot). */
   void (*free)(void *ctx, uint64_t pa, uint8_t *cpu, uint64_t bytes);
   /* Optional, for buffer objects larger than contiguous RAM comes in: bytes of zeroed RAM as
    * 16 KiB-aligned 16 KiB pages, not necessarily contiguous, with one contiguous CPU view.
    * *token names it to page_pa (the page at a 16 KiB-aligned offset) and free_pages.
    * NULL: alloc serves every buffer object. */
   int (*alloc_pages)(void *ctx, uint64_t bytes, void **token, uint8_t **cpu);
   uint64_t (*page_pa)(void *ctx, void *token, uint64_t offset);
   void (*free_pages)(void *ctx, void *token);
   /* Optional: alloc for client buffer objects (GEM_CREATE), which a platform maps write-combined for the CPU as
    * asahi's kernel maps them: the GPU reaches client memory non-snooping (UAT AttrIndex 2), so through a cached
    * CPU view a client's writes could stay in the CPU's caches where the GPU never sees them (Windows, session
    * 140: textures uploaded by the CPU showed old memory). free gives them back. NULL: alloc. alloc_pages, used
    * for client objects only, should follow the same rule. */
   int (*alloc_client)(void *ctx, uint64_t bytes, uint64_t *pa, uint8_t **cpu);
};

struct agx16_regions {
   uint64_t handoff, ttbat, tables, shared_l2; /* sgx gfx-handoff, gpu-region, gfx-shared(-l2)-region */
   uint64_t data_pa, data_size;                /* loaded firmware DATA */
   uint64_t sgx;                               /* GPU MMIO base */
   uint64_t asc;                               /* gfx-asc (firmware coprocessor) MMIO base */
};

struct agx16_rtkit {
   uint32_t version, iop_power, ap_power, unexpected;
   uint32_t endpoints[8]; /* offered endpoints, bit per endpoint, 32 per word */
   uint64_t crash_buffer, crash_message;
   uint32_t crash_buffer_bytes;
   bool crashed;
};

/* A firmware/GPU object: host-window VA (0: client-only), CPU view, PA, client and lower GVAs. */
struct agx16_obj {
   uint64_t va, pa, size, bytes, pte, client, lower;
   uint8_t *cpu;
};

enum agx16_gobj { /* queue graphs and compute unit 0, in the hardware-validated allocation order */
   G_C_NOTIFIER, G_C_THRESHOLD, G_C_JOB_LIST, G_C_QINFO, G_C_QSTATE, G_C_USER_STAMP,
   G_TA_QINFO, G_TA_QSTATE, G_TA_USER_STAMP, G_TA_FW_STAMP, G_FS_QINFO, G_FS_QSTATE,
   G_FS_USER_STAMP, G_R_NOTIFIER, G_R_FS_NOTIFIER, G_R_THRESHOLD, G_TA_JOB_LIST, G_FS_JOB_LIST,
   G_LEGACY_EMPTY, G_REGISTRATION_BARRIER, G_SCHED_CTX, G_C_FW_STAMP, G_C_RING, G_TA_RING,
   G_FS_FW_STAMP, G_FS_RING,
   G_CU_UMA_PAGE, G_CU_POOL, G_CU_POOL_STATE, G_CU_PAGE_LIST, G_CU_ITS, G_CU_PREEMPT,
   G_CU_CONTEXT_STORE, G_CU_AUX, G_CU_WORK, G_CU_SEQ, G_CU_BARRIER,
   G_CDM_STREAM, G_USC_BASE_PAGE, G_IOTO_PROGRAM, G_CODE_CONTAINER, G_OUT_BUFFER,
   /* render (only with agx16_session.render set; appended so compute VAs never move): render
    * allocator unit 0, PB record set and heap, render pass slot 0 (aurora pools.rs, resources.rs
    * PbRecordSet, slots.rs PassSlot/PassCmds) */
   G_RU_DESCRIPTOR, G_RU_SUBMITTED, G_RU_AUX, G_RU_POOL, G_RU_STATE, G_RU_LIST,
   G_PB_CACHED, G_PB_BLOCKS, G_PB_PAGES, G_PB_NC, G_PB_HEAP,
   G_PS_FS_WORK, G_PS_TA_WORK, G_PS_TA_SEQ, G_PS_FS_SEQ, G_PS_BARRIERS, G_PS_AUX, G_PS_PRE0,
   G_PS_PRE1, G_PS_PRE2, G_PS_TPC, G_PS_TILEMAP, G_PS_HEAP, G_PS_SCENE_USER, G_PS_SCENE_LIST,
   G_PS_FS_SCRATCH, G_PS_TA_SCRATCH, G_PS_SCENE, G_PS_ITS, G_PS_UTS,
   G_COUNT,
};

/* One compute job's user-mode bytes (what a UMD would hand the kernel). NULL blobs: Borealis's
 * no-launch timestamp-carrier stream. */
struct agx16_job_blobs {
   const uint8_t *usc_base_page, *ioto_program, *code_container, *cdm_stream;
   uint32_t usc_base_page_len, ioto_program_len, code_container_len, cdm_stream_len;
};

#define AGX16_CLIENT_CTX 5
#define AGX16_CDM_GVA    0x7040000000ull
#define AGX16_OUT_GVA    0x7041000000ull

/* Same-boot recovery: what the last attempts found and did (agx16_session_recover and its steps). Every field is
 * diagnosis; nothing here decides anything after the attempt. */
#define AGX16_RECOVER_RATE 32u /* handshakes in AGX16_RECOVER_RATE_US at most (Linux g16's rule) */
struct agx16_recovery {
   uint32_t attempts, recovered, failed; /* agx16_session_recover */
   uint32_t handshakes;                  /* phase-1 halts answered (2, then 0 after the firmware's 3) */
   uint32_t phantoms;                    /* handshakes that found no halt: nothing in flight, phase 0 for 50 ms */
   uint32_t further_halts;               /* the last attempt: halts answered while it drained */
   int32_t status;                       /* the last attempt or handshake: 0, or its code */
   uint32_t step;                        /* where it ended: AGX16_RECOVER_STEP_* */
   uint32_t phase_first, phase_last;     /* the last handshake: the phase it found, the last one it read */
   uint64_t generation, generation_end;  /* FirmwareData +0x4fa0 at its phase 1 and at its phase 3 */
   uint32_t halt_us, ack_us;             /* its entry to phase 1; its answer 2 to the firmware's 3 */
   uint32_t drain_us, total_us;          /* the last attempt's drain and the whole of it */
   uint32_t job_kind, job_n, job_target; /* the job in flight at the last phase 1 (kind 0: none) */
   uint32_t ta_unfinished;               /* a render whose TA stage had not finished at phase 1 */
   uint32_t tpc_cleared;                 /* bytes of its TPC storage cleared before the answer */
   uint32_t fault_bank;                  /* first bank with a fault recorded at phase 1, or AGX16_FAULT_NONE: the one
                                          * selected already if its first read shows one, else the scan's first */
   uint32_t banks_read;                  /* banks scanned (0: no 64-bit register access in the platform) */
   uint64_t fault_selector;              /* the bank selector as found; written back after the scan */
   /* the scan's reads, one per bank; addr: the register << 6 */
   uint64_t fault_status[AGX16_FAULT_BANKS], fault_addr[AGX16_FAULT_BANKS];
   /* fault_bank's status and address (<< 6), 0 without one. For the bank selected already, the read before any
    * selector write (Glass's G15C first_fault_status/addr): the scan reads that bank again, and a status that
    * clears on read would leave the second read empty. */
   uint64_t first_fault_status, first_fault_addr;
   uint32_t snapshot_count;              /* nonzero entries of the FirmwareData snapshot at phase 1 */
   uint32_t snapshot_index[4];
   uint64_t snapshot[4];                 /* the first four nonzero entries */
   int32_t snapshot_match;               /* the entry whose high word is the job's target stamp, or -1 */
   uint32_t completion_lag[3];           /* TA, FS, compute: channel producer minus COMPLETION after the drain */
   uint64_t job_list[3][2];              /* TA, FS, compute job lists (head, tail) after the drain */
   uint32_t fault_events;                /* event records of type 0, 4 or 8 the service drained (Glass's G15C rule) */
   uint32_t last_fault_event[4];
};
enum agx16_recover_step {
   AGX16_RECOVER_STEP_OK = 0,
   AGX16_RECOVER_STEP_PRECHECK = 1,  /* recovery not set, or the session not ready */
   AGX16_RECOVER_STEP_HANDSHAKE = 2, /* phase 1 -> 2 -> 3 -> 0 */
   AGX16_RECOVER_STEP_RATE = 3,      /* more than AGX16_RECOVER_RATE halts in AGX16_RECOVER_RATE_US */
   AGX16_RECOVER_STEP_SNAPSHOT = 4,  /* recover_snapshot set and no entry names the job */
   AGX16_RECOVER_STEP_HALTS = 5,     /* more than AGX16_RECOVER_MAX_HALTS further halts while draining */
   AGX16_RECOVER_STEP_DRAIN = 6,     /* the queues did not drain in their window or the whole budget */
};

/* Render coverage (G6 of the M4 plan, 2026-12-26): layered targets and pass slot 0's growth. Opt-in through the first
 * fields, set before prepare; all zero (the default) keeps agx16 as it was: layered renders refused (-82), a TPC or
 * tilemap past pass slot 0's 1 MiB refused (-83), the PB heap as prepare made it (agx16kmd and aura keep that).
 *   max_layers         layered renders (cube maps, arrays) up to this many layers, AGX16_MAX_LAYERS at most, in one
 *                      TA/FS pass as the G16G encoders lay them out (agx16_render_geometry: tilemap and TPC per layer,
 *                      the layer metadata at the pass heap's +0x200; aurora g16 encode.rs). 0 or 1: one layer.
 *   grow[span]         4 MiB chunks the TPC, the tilemap and the PB heap may grow by, after retirement only
 *                      (agx16_session_render_room), at most AGX16_GROW_*_MAX each. prepare fixes them in cap[].
 *   partial_zs_store   a partial render stores depth and stencil: the FS work's partial-pass ZLS word (+0x938) gets
 *                      the Z and S store bits whenever the plane is bound (Glass's G15C rule, "matching G17/M5
 *                      PARTIAL_STORE"; the bits are Mesa's ZLS Control: S store 18, Z store 19). The register list's
 *                      ZLS word, the render's own, keeps the command's value.
 * A chunk is never freed or moved: chunks only add to a span, in client-GVA order after the span's prepared object (the
 * TPC also in the firmware window, inside a range prepare reserved, because TA work +0x760 names it there), and stay
 * mapped and owned for the session's life, so the most a session can hold is its prepared spans plus cap[] chunks each
 * (the policy of Glass's FAILURE-MODES-target-rebuild.md: bounded, reused after retirement, never unbounded). A census
 * that maps agx16's client objects into other VMs appends chunk[0 .. chunks) in that order after the g[] objects. Built
 * and host-tested (tests/agx16_room_check.c); untested on the Air (session 191). */
#define AGX16_MAX_LAYERS       2048u        /* D3D11's and Vulkan's array-layer maximum; layer_mode holds layers - 1 */
#define AGX16_GROW_CHUNK       0x400000ull  /* 4 MiB */
#define AGX16_GROW_TPC_MAX     3u           /* the TPC's client room: 16 MiB from PASS_BASE + 0x400000 to the tilemap */
#define AGX16_GROW_TILEMAP_MAX 3u           /* as the TPC: 13 MiB with pass slot 0's 1 MiB */
#define AGX16_GROW_PB_MAX      14u          /* 64 blocks (J715's heap) + 14 x 32 = 512, aurora's g16 heap */
#define AGX16_GROW_CHUNKS      (AGX16_GROW_TPC_MAX + AGX16_GROW_TILEMAP_MAX + AGX16_GROW_PB_MAX)
enum agx16_span { AGX16_SPAN_TPC, AGX16_SPAN_TILEMAP, AGX16_SPAN_PB, AGX16_SPANS };
struct agx16_room {
   /* the platform's, before prepare */
   uint16_t max_layers;
   uint8_t grow[AGX16_SPANS];
   bool partial_zs_store;
   /* agx16's */
   uint8_t cap[AGX16_SPANS];                 /* grow[] as prepare fixed it (the TPC's firmware range is reserved) */
   uint32_t chunks;                          /* chunk[] in the order they were added: a census appends them so */
   uint8_t span[AGX16_GROW_CHUNKS];
   struct agx16_obj chunk[AGX16_GROW_CHUNKS];
   uint32_t grown[AGX16_SPANS];              /* chunks per span */
   bool broken;                              /* a chunk could not be mapped: no growth from then on */
   /* diagnosis only */
   uint32_t calls, refused, alloc_failed;
   uint32_t pb_short;                        /* blocks the last render wanted past the PB's bound: partial renders */
};

struct agx16_session {
   const struct agx16_platform_ops *ops;
   void *ctx;
   struct agx16_regions r;
   struct agx16_perf perf;
   uint32_t power_sample_clks;
   struct agx16_layout lay;
   struct agx16_obj obj[AGX16_OBJECT_COUNT];
   struct agx16_obj chan_state[AGX16_CHANNELS], chan_ring[AGX16_CHANNELS];
   struct agx16_obj g[G_COUNT];
   struct { uint16_t index; uint64_t pa; uint8_t *cpu; } l3[16];
   int l3_count;
   struct agx16_obj lower_root, lower_l2, lower_l3;
   struct { uint32_t key; uint64_t pa; uint8_t *cpu; } ctab[64]; /* client tree tables */
   int ctab_count;
   struct agx16_obj client_root;
   uint8_t loader[AGX16_LOADER_RECORDS * AGX16_LOADER_STRIDE];
   uint32_t devctl_producer, producer[AGX16_CHANNELS];
   uint64_t root_va;
   struct agx16_rtkit rtkit;
   /* diagnostics */
   uint32_t ring_service, events, fwlog_lines, last_event[18];
   uint32_t c_jobs; /* compute jobs retired on pipe 0 (the next one is c_jobs + 1) */
   /* A later job's completion wait (the first keeps its 50 ms settle): how long every completion
    * sign must hold, and the poll step. 0: 1000 us each, the bring-up values. */
   uint32_t settle_us, poll_us;
   bool render;      /* set before prepare: allocate the render objects too */
   uint32_t client_ctx; /* GPU context of render work (0: AGX16_CLIENT_CTX); agx16_uapi sets it */
   /* The VM binding epoch every TA, FS and compute work carries (one byte on 25G83, at the offset
    * where G15C's 26B123 work keeps its 8-byte binding generation). 0 means 1, the value agx16 has
    * always used. A client that changes a context's page-table roots between jobs bumps it, as
    * Glass's G15C backend does per VM switch (1..255, never 0). */
   uint8_t binding_generation;
   uint32_t pb_heap_blocks; /* PB heap in 128 KiB blocks (0: aurora's 512 = 64 MiB) */
   /* Same-boot recovery, set by the platform before the first job (agx16_session_recover below). recover: a halt
    * for recovery (FirmwareData phase 1) leaves the job in flight and the session ready, and agx16_session_poll
    * returns AGX16_HALTED for the caller to recover; unset (the default), a halt is a loss as it always was.
    * recover_snapshot: an attempt also needs the firmware's snapshot to name the job in flight (the snapshot's
    * layout is unverified: keep it off until a hardware run shows it). */
   bool recover, recover_snapshot;
   struct agx16_recovery rec;
   uint64_t rec_times[AGX16_RECOVER_RATE]; /* when the last AGX16_RECOVER_RATE handshakes answered */
   uint32_t rec_next;
   /* After a recovery the next compute and the next render install their units again: the UMA manager and pool
    * (with the count every earlier job completed), the full work images and, for a render, a fresh PB epoch
    * behind an InitBM. */
   bool c_fresh, r_fresh;
   uint32_t r_posts; /* renders posted on render pair 0, retired or not (the FS queue is new only for the first) */
   uint32_t r_draws; /* renders retired on render pair 0 */
   uint8_t *rscratch; /* 32 KiB of render encoding scratch (heap) */
   uint64_t r_submitted;               /* the render UMA descriptor's submitted count */
   uint64_t r_tilemap_dirty, r_heap_dirty; /* pass slot 0 spans the last render dirtied */
   struct agx16_room room; /* render coverage (G6): layered targets, growth; opt-in (above) */
   /* Firmware timestamps (G6, part 2), opt-in, settable while no job is in flight. With its_per_job set, every
    * compute post clears the compute unit's ITS cells (G_CU_ITS, start and end) first, as Glass's G15C clears its
    * units' ITS before every job: the firmware writes a start only into an empty cell (an inference from aura's
    * logged repeated compute runs, whose ITS ticks span from the first job's start to the last job's end), so
    * without the clear every later job reports the first job's start. A render's cells (its scene's
    * AGX16_SCENE_ITS) are cleared by every render already. agx16_session_poll then also reports the retired job's
    * ITS (agx16_job_result.its). Unset (the default): agx16 as before (agx16kmd, aura), nothing cleared, its[] 0. */
   bool its_per_job;
   /* Session 191's evidence (G6, part 3): every event record the service drained, counted by its type word (type
    * 15 and above at [15]), and the newest one whose type is not 1. On 25G83 the stage events of finished work are
    * type-1 records (aurora g16 event.rs); a fault, timeout or channel error, or a kind agx16 does not answer (a PB
    * growth request on another firmware) would be another type. Diagnostics only: nothing here acts on them. */
   uint32_t event_types[16];
   uint32_t last_other_event[18];
   /* the package whose mappings are installed (agx16_session_run_package replays it) */
   uint32_t pkg_backings;
   uint64_t pkg_size[64];
   uint8_t *pkg_cpu[64];
   /* The one job in flight, compute or render (agx16_session_*_post .. agx16_session_poll). */
   struct {
      uint32_t kind;                 /* 0 none, AGX16_JOB_COMPUTE, AGX16_JOB_RENDER */
      bool first;                    /* its pipe's first job: the 50 ms settle */
      uint32_t n, target;            /* compute job ordinal or render pair draw; its stamp */
      uint32_t head, ta_head, fs_head;
      uint64_t submitted, tilemap_dirty, heap_dirty; /* render state committed at retirement */
      uint64_t tpc_dirty;            /* render: the TPC bytes it uses (cleared at a halt before its TA ends) */
      uint64_t start_us, stable_us;
   } job;
   char why[96];
   /* agx16_session_ready succeeded: the firmware holds the GPU on (IDLE_POWER_OFF 0), so the GPU's registers
    * answer. agx16 clears it when the firmware's state becomes unknown: a firmware crash seen on the mailbox (-30,
    * from any call), a halt for recovery (-35, -63, -85) or a registration or job that ran out of time (-51, -64,
    * -86), or a recovery that failed (-90 .. -94, -104 .. -106); each of those also publishes S1 again in the GLOBALS
    * selectors (upstream aurora's write-back after a fail-stop). With `recover` set a halt (phase 1) is not one of
    * them: it stays ready for agx16_session_recover. A platform that powers the GPU off, or finds it off (Windows
    * back from hibernation), clears it too, and should publish S1 itself (agx16_session_set_pstate): agx16 cannot
    * see the GPU's power. */
   bool ready;
};

/* Allocate and encode every host object and table (host-only; nothing published). */
int agx16_session_prepare(struct agx16_session *s, const struct agx16_job_blobs *job);
/* The stopped-epoch publication: PPL handoff words, shared L2, root[2], TTBAT 0 and the client
 * context. Call with the firmware cold (RUN clear). */
int agx16_session_publish(struct agx16_session *s);
/* After publish: GPU context ctx (1..63) translates through ttb0 (and ttb1; 0 for none), or nothing (ttb0 == 0),
 * for a VM another driver builds (AppleAgxWddm's G16G backend: Windows' page tables). The caller invalidates the
 * context's TLB entries when it replaces or clears a root. */
int agx16_session_set_context(struct agx16_session *s, uint32_t ctx, uint64_t ttb0, uint64_t ttb1);
/* fw_boot, then InitData to READY (boot controls 1-3). */
int agx16_session_ready(struct agx16_session *s);
/* Register the scheduling context through render pair 0's TA queue. */
int agx16_session_register(struct agx16_session *s, uint32_t *context_word);
/* Run the prepared compute job on pipe 0; returns 0 once its stamps retire.  Callable again for
 * the next job (aurora engine.rs: job n takes ring slot n-1, counter/threshold n, stamp(n)); the
 * caller may rewrite the stream, code or buffers in between, while the pipe is idle. */
/* A client's compute command (asahi CMD_COMPUTE): its control stream [cdm_base, cdm_end) and
 * attachments ({pointer, size} pairs) in the client VM of context ctx (0: AGX16_CLIENT_CTX), with
 * that queue's USC base; retired before returning, as agx16_session_compute's jobs. */
int agx16_session_compute_cmd(struct agx16_session *s, uint64_t cdm_base, uint64_t cdm_end,
                              const uint64_t (*att)[2], unsigned n_att, uint64_t usc_base, uint32_t ctx,
                              uint32_t *its_ticks);
int agx16_session_compute(struct agx16_session *s, uint64_t usc_base, uint32_t *its_ticks);
/* Replace the job's user bytes (USC base page, Ioto program, code container, CDM stream) while
 * compute pipe 0 is idle; the next agx16_session_compute runs them. */
int agx16_session_load_job(struct agx16_session *s, const struct agx16_job_blobs *job);
/* Map [pa, pa+bytes) at client GPU VA gva (all 16 KiB aligned; the range must be unmapped) in the
 * job's address space (context AGX16_CLIENT_CTX), uncached like the other client leaves.  Usable after
 * publish: a new leaf replaces an invalid entry, which the GPU does not cache. */
int agx16_session_map(struct agx16_session *s, uint64_t gva, uint64_t pa, uint64_t bytes);
#define AGX16_DATA_GVA 0x7042000000ull /* the user data window of agx16test.sys */
/* Render (render pair 0, PB slot 0, pass slot 0), after agx16_session_register and with every
 * user mapping in place (agx16_session_map): the TA and FS work of one drm_asahi_cmd_render
 * (struct agx16_cmd_render in agx16_render.h), published the way aurora g16 engine.rs
 * prefix_render/publish_prefix_body does for a first render. Returns 0 once both stages retire. */
struct agx16_cmd_render;
struct agx16_attachment;
struct agx16_render_status {
   uint32_t ta_stamp, fs_stamp, ta_fw_stamp, fs_fw_stamp; /* service and firmware stamps */
   uint32_t ta_read, ta_write, fs_read, fs_write;         /* queue cursors */
   uint32_t target, phase, elapsed_us;
};
/* The render command and attachment counts are within what agx16_session_render handles: 0, or
 * -82. */
int agx16_render_check(const struct agx16_cmd_render *cmd, unsigned n_vertex_att, unsigned n_fragment_att);
/* The same with layered targets of up to max_layers layers (0 or 1: one layer; at most AGX16_MAX_LAYERS): 0, or -82.
 * agx16_render_check is this with max_layers 1; a session's own posts use its room.max_layers. */
int agx16_render_check_layers(const struct agx16_cmd_render *cmd, unsigned n_vertex_att, unsigned n_fragment_att,
                              unsigned max_layers);
/* The bytes pass slot 0's TPC, tilemap or PB heap has now: its prepared object and its chunks (G6). */
uint64_t agx16_span_bytes(const struct agx16_session *s, unsigned span);
/* The PB blocks a render wants before it starts (Asahi's minimum, which Glass's J313 backend applies too: one 128 KiB
 * block per 128 tiles of 32 x 32 pixels, rounded up to 8 blocks; layers do not count on one cluster). A scene that
 * needs more than the heap has is the firmware's to finish in partial renders. */
uint32_t agx16_render_pb_blocks(const struct agx16_cmd_render *cmd);
/* G6: make room for the render cmd describes, with no job in flight (after the last one retired), before its post:
 * the TPC and tilemap grow in 4 MiB chunks to what its geometry uses and the PB heap towards agx16_render_pb_blocks,
 * each within its cap (room above). Every bound is checked before anything is allocated. A chunk is RAM from alloc,
 * zeroed, mapped in agx16's own client context and, for the TPC, in the firmware window; a PB that grew is installed
 * again with the next render (a fresh PB epoch behind an InitBM, as after a recovery). *added (may be NULL) says how
 * many chunks this call added: a platform that maps agx16's client objects into its own VMs maps those before the post.
 * Returns 0 (room; the PB may still be short of what the render wanted: room.pb_short, the firmware's partial renders;
 * a PB chunk that failed, as -120 or -121 below, is no error once the TPC and tilemap fit), -80 (no render objects),
 * -82 (geometry agx16 does not handle), -83 (a TPC or tilemap past its cap: nothing allocated), -88 (a job in flight:
 * nothing allocated), -120 (no RAM for a TPC or tilemap chunk: the chunks added before it stay, the render does not fit
 * yet) or -121 (a chunk could not be mapped: growth stops for good, and a render that needs more does not fit). Nothing
 * reaches the firmware here. */
int agx16_session_render_room(struct agx16_session *s, const struct agx16_cmd_render *cmd, unsigned *added);
int agx16_session_render(struct agx16_session *s, const struct agx16_cmd_render *cmd,
                         const struct agx16_attachment *vertex_att, unsigned n_vertex_att,
                         const struct agx16_attachment *fragment_att, unsigned n_fragment_att,
                         uint64_t usc_base, struct agx16_render_status *st);
/* A captured Borealis render as one byte package (tools/agx16_render_run.py build_package):
 *   u64 magic AGX16_RPKG_MAGIC, n_maps, n_backings, n_vertex_att, n_fragment_att, usc_base;
 *   the 320-byte drm_asahi_cmd_render; attachments (24 bytes each, vertex then fragment);
 *   maps {u64 va, size, backing, offset}; backings {u64 size, data offset from the package
 *   start}; the backings' bytes.
 * agx16_session_run_package gives every backing RAM (the one the USC window's first page names
 * is the session's own USC base page), copies its bytes, maps every mapping into the client
 * context and runs agx16_session_render. *target and *target_bytes then name the CPU view of the
 * first fragment attachment (the render target) for the caller to read back. Called again with a
 * package of the same layout (backing count and sizes), it copies the bytes into the installed
 * backings and renders again without mapping anything. */
#define AGX16_RPKG_MAGIC 0x31524e4452584741ull /* "AGXRNDR1" */
int agx16_session_run_package(struct agx16_session *s, const uint8_t *pkg, uint64_t len,
                              struct agx16_render_status *st, const uint8_t **target,
                              uint64_t *target_bytes);

/* Client GVA of the render PB page list (inside aurora's DYNAMIC window, clear of the CDM,
 * output and data windows). */
#define AGX16_PB_PAGES_GVA 0x7050000000ull

/* Asynchronous jobs. One job is in flight at a time, compute or render, on the same pipe and
 * objects as the calls above (which are post, then poll until it retires). A post encodes and
 * publishes one job and returns at once: 0, or negative with nothing published (-88 while a job
 * is in flight). ctx 0 means AGX16_CLIENT_CTX. agx16_session_poll never blocks: 1 once the job has
 * retired (and settled), 0 while it runs or there is none, negative when it failed (halt -63/-85,
 * the completion signs still not all holding AGX16_JOB_TIMEOUT_US after the post -64/-86, mailbox -30); the job is
 * then dropped, the firmware's state is unknown, the session is no longer ready (s->ready cleared) and S1 is published
 * again in the GLOBALS selectors (as every agx16 failure that clears ready does). With s->recover set, a halt at
 * phase 1 is AGX16_HALTED instead, the job kept in flight and the session ready for agx16_session_recover (below);
 * phase 3 there, which only follows the host's answer, stays a loss.
 * (Added 2026-12-11. Its first run on hardware is session 184; every synchronous call above goes through it.) */
#define AGX16_JOB_COMPUTE 1
#define AGX16_JOB_RENDER  2
/* The host's job timeout: longer than the firmware's own kill of a pass that stops making progress (two of its
 * 1500 ms progress checks, agx16_initdata.c), so a hung pass shows as the firmware's halt (-63/-85) first. */
#define AGX16_JOB_TIMEOUT_US 5000000u
struct agx16_job_result {
   uint32_t kind;                  /* the retired job: AGX16_JOB_COMPUTE or AGX16_JOB_RENDER */
   uint32_t its_ticks;             /* compute: the dispatch's ITS ticks */
   struct agx16_render_status st;  /* render: the stamps and cursors at the last poll */
   /* With its_per_job (G6): the retired job's ITS as the firmware wrote them (0: not written), read after its
    * settle and the platform's invalidate. Compute: [0] start, [1] end (G_CU_ITS +0, +8), [2] [3] 0. Render: [0] TA
    * start, [1] TA end, [2] FS start, [3] FS end (the scene's AGX16_SCENE_ITS +0x00, +0x08, +0x20, +0x28). The tick
    * rate is unverified on 25G83: 24 MHz fits aura's logged compute runs; the M4's CPU counter runs at 1 GHz. */
   uint64_t its[4];
};
int agx16_session_compute_post(struct agx16_session *s, uint64_t cdm_base, uint64_t cdm_end,
                               const uint64_t (*att)[2], unsigned n_att, uint64_t usc_base, uint32_t ctx);
int agx16_session_render_post(struct agx16_session *s, const struct agx16_cmd_render *cmd,
                              const struct agx16_attachment *vertex_att, unsigned n_vertex_att,
                              const struct agx16_attachment *fragment_att, unsigned n_fragment_att,
                              uint64_t usc_base, uint32_t ctx);
int agx16_session_poll(struct agx16_session *s, struct agx16_job_result *res);
/* The job in flight, if any: AGX16_JOB_COMPUTE, AGX16_JOB_RENDER or 0. */
static inline uint32_t agx16_session_busy(const struct agx16_session *s) { return s->job.kind; }

/* ---- Same-boot recovery (25G83; the G4 step of the M4 port, 2026-12-25) -------------------------------------
 * With s->recover set, a job whose firmware halts for recovery (FirmwareData phase 1) is not a loss:
 * agx16_session_poll returns AGX16_HALTED with the job still in flight and the session ready, and the caller runs
 * agx16_session_recover (or its three steps, in order: handshake, drain until quiet, resync). After it the job in
 * flight has ended (its work aborted by the firmware, never retired), the session is ready and the next job runs.
 * Any failure on the way is a loss as before: the session is no longer ready and S1 is published again.
 * A job that times out without a phase 1 (-64, -86) stays a loss. Built and host-tested only: untested on the Air. */
#define AGX16_HALTED (-89)
#define AGX16_RECOVER_RATE_US 10000000u  /* the window of AGX16_RECOVER_RATE handshakes */
#define AGX16_RECOVER_PHASE_US 1000000u  /* one handshake: phase 1 (with a job in flight) and phase 3, from its start */
#define AGX16_RECOVER_PHANTOM_US 50000u  /* nothing in flight and phase 0 this long: no halt (a phantom report) */
#define AGX16_RECOVER_TOTAL_US 1500000u  /* the whole attempt (a caller under dxgkrnl's 2 s TdrDelay) */
#define AGX16_RECOVER_WINDOW_US 500000u  /* the drain after each handshake, up to the next halt or drained */
#define AGX16_RECOVER_IDLE_US 20000u     /* consumed and idle this long: drained (aborted work writes no stamps) */
#define AGX16_RECOVER_MAX_HALTS 32u      /* further halts answered while draining */
/* The FirmwareData phase word: 0 running, 1 halted, 2 answered, 3 aborted; 0 before prepare. */
uint32_t agx16_session_phase(struct agx16_session *s);
/* All of it: the handshake, the drain (answering at most AGX16_RECOVER_MAX_HALTS further halts), the resync. The
 * budgets hold however often the firmware halts again: the whole attempt ends within AGX16_RECOVER_TOTAL_US of its
 * start and each drain within AGX16_RECOVER_WINDOW_US of its handshake (both checked before every further answer as
 * well), and a further handshake waits at most what is left of AGX16_RECOVER_TOTAL_US, so a caller holding a lock
 * holds it that long at most (plus one poll step). 0: recovered, or there was no halt (nothing in flight and phase 0
 * for AGX16_RECOVER_PHANTOM_US). Negative: a loss (-30 a crash on the mailbox, -90 not ready or recover not set, -91
 * a phase out of order, -92 the generation changed, -93 no phase 1 (a job in flight) or no phase 3 in
 * AGX16_RECOVER_PHASE_US, -94 the rate limit, -104 the drain did not end within its window or the attempt's budget
 * (a further handshake that ran out of it included), -105 too many further halts, -106 the snapshot names no job
 * (recover_snapshot only)). s->rec records the attempt. */
int agx16_session_recover(struct agx16_session *s);
/* Step 1, one handshake. At phase 1, before the answer: the generation, the 8 fault banks (the selector restored
 * after), the snapshot, and a render in flight whose TA stage has not finished gets its TPC storage cleared; then
 * on_phase1(ctx) when not NULL. has_inflight: a job of the caller's is in flight (then phase 0 is waited on for a
 * phase 1 up to AGX16_RECOVER_PHASE_US; without one, phase 0 for AGX16_RECOVER_PHANTOM_US is a phantom). Returns 0
 * answered (the firmware runs again), 1 no halt (phantom), or a loss as above. */
int agx16_session_recover_handshake(struct agx16_session *s, bool has_inflight, void (*on_phase1)(void *ctx),
                                    void *ctx);
/* The same, waiting at most limit_us from its start (0, or more than AGX16_RECOVER_PHASE_US: AGX16_RECOVER_PHASE_US):
 * for a further halt while a caller drains, with what is left of its AGX16_RECOVER_TOTAL_US. Running out of a limit
 * shorter than AGX16_RECOVER_PHASE_US is the attempt's budget: a loss, -104 (step AGX16_RECOVER_STEP_DRAIN). */
int agx16_session_recover_handshake_within(struct agx16_session *s, bool has_inflight, void (*on_phase1)(void *ctx),
                                           void *ctx, uint32_t limit_us);
/* Step 2's test, after the handshake: 2 drained (every queue consumed, every channel caught up, every completion
 * stamp at its target), 1 consumed and idle with a stamp short (an aborted job never writes its stamps: drained
 * once it holds AGX16_RECOVER_IDLE_US), 0 not yet. */
int agx16_session_recover_quiet(struct agx16_session *s);
/* Step 3, once drained: the job in flight ends (its ordinal used), every completion sign it never wrote gets the
 * value a finished job leaves, the compute unit and pass slot 0 are scrubbed, and the next compute and render
 * install their units again (UMA with the completed count, a fresh PB epoch behind an InitBM). */
void agx16_session_recover_resync(struct agx16_session *s);

/* Service the mailbox and drain the receive rings once. */
int agx16_session_service(struct agx16_session *s);

/* Performance state (agx16.h: AGX16_GLOBALS_PSTATE0..2). After prepare, publish state (1 .. perf.count - 1, the
 * session's perf table: 1..9 on the J715, 338..1470 MHz) as state * 100 in the three GLOBALS selectors, each
 * written and cleaned as every other host word the firmware reads. No device control follows: the firmware reads
 * the selectors itself (aurora service_power). Before agx16_session_ready it changes what InitData publishes (the
 * firmware imports the globals at IMPORT_GLOBALS). Unverified on hardware: on a GPU booted without the PMP the
 * firmware may follow a raise, ignore it or stall. The J715 is fanless and agx16 has no GPU temperature: keep raised
 * states opt-in and short (agx16 itself ends a raise only when it loses the firmware: a platform that allows one
 * should end it on its own clock). Host memory only: it does not look at ready, so S1 can still be published after a failure (agx16 publishes
 * S1 itself on every failure that clears ready, and a platform's own loss path should too). Returns 0,
 * -110 before prepare, -111 for state 0, above the top or with no valid perf table (nothing written then). */
int agx16_session_set_pstate(struct agx16_session *s, uint32_t state);
/* The published selectors (sel[3], hundredths of a state) and the state the GPU runs at (*live: sgx +
 * AGX16_SGX_PSTATE_LIVE, low 4 bits, through ops->rd32). Returns
 *    0     live read, a row of the perf table (0 .. perf.count - 1);
 *    1     live not read: the session is not ready (never reached READY, or a failure since cleared ready);
 *    2     live not a row of the table: the register read above the top (a GPU that is off may read all ones),
 *          or there is no valid perf table to name it by (then the register is not read);
 *    -110  before prepare (no selectors either).
 * live is AGX16_PSTATE_UNKNOWN unless the call returns 0. The register is read only while ready is set, and ready
 * only says that the firmware came up and has not failed since: whether the GPU is powered now is the caller's
 * to check (a GPU MMIO read of a powered-down block can take the whole SoC down). Callers check their power domain
 * first, or clear ready whenever they cannot vouch for it. */
#define AGX16_PSTATE_UNKNOWN 0xffffffffu
int agx16_session_read_pstate(struct agx16_session *s, uint32_t *live, uint32_t sel[3]);

/* agx16's own RTKit client (used when the platform leaves fw_boot NULL). */
int agx16_rtkit_boot(struct agx16_session *s);
int agx16_rtkit_send(struct agx16_session *s, uint8_t ep, uint64_t msg);
int agx16_rtkit_recv(struct agx16_session *s, uint8_t *ep, uint64_t *msg);

#ifdef __cplusplus
}
#endif
#endif
