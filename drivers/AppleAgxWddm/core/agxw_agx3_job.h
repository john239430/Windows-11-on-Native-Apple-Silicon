/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G17_JOB_H
#define AGXW_G17_JOB_H
/*
 * J813 (T8142, G17G, firmware 25G76) first render job: the 256x256 native
 * triangle, run once, synchronously, after agxw_g17_boot_run reached RUNNING.
 * WDK-free and polled.
 *
 * Original C written from the public Linux M5 backend at
 * e50ba38b24140fc0751b811ea093c8f843bcec76 (drivers/gpu/drm/asahi/
 * m5/resources/graphics_job.rs, graphics_queues.rs, graphics_usc.rs,
 * graphics_memory.rs, parameter_buffer.rs, target_memory.rs,
 * firmware_view.rs; m5/resources.rs; mmu/m5_context.rs; m5/live_boot.rs
 * submit_application and install_graphics_queues; m5/command.rs
 * translate_render_command; m5/drm.rs), dual-licensed, MIT option used.
 * Record encodings come from agxw_agx3_render.h and agxw_agx3_sksm.h.
 * See integration/agx-wddm-g17-job/README.md and FAILURE-MODEL.md.
 *
 * Sequence (Linux generation 1): user VM (owned 42/42 root, private empty
 * upper root, non-global leaves) with the bundle's pages; translate the
 * triangle UAPI values; claim context 5; USC pool, parameter buffer, target
 * memory and compute storage at the J813-logged placements; job graph,
 * signals, queue graph, job list, SKSM rings and their lower aliases; PB and
 * UMA descriptor slots. Then (never unwound) install -> TTBAT[5] -> draw
 * producer -> doorbell -> poll, read back and check the pixels.
 *
 * Every allocation is retained forever: nothing here frees or unmaps. Any
 * failure after the descriptor tables are attached calls agxw_g17_boot_fault
 * (both CPUs stopped, GFX then GFX1) and leaves every page in place.
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_boot.h"
#include "agxw_agx3_bundle.h"
#include "agxw_agx3_compute.h"
#include "agxw_agx3_render.h"
#include "agxw_agx3_translate.h"
#include "agxw_agx3_uapi.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_G17_JOB_CONTEXT 5u
#define AGXW_G17_JOB_MAX_RUNS 64u
#define AGXW_G17_JOB_JOURNAL 256u
/* Each cached target/TPC can grow geometrically up to 4 MiB; prior backing
 * remains owned and participates in scrub/rebind. */
#define AGXW_G17_JOB_RETIRED_TARGETS 40u
/* 64-slot LRU target-geometry cache (slot 0 = target/tpc/deflake; slots 1..63
 * lazily allocated on geometry-switch misses to eliminate WC memset +
 * encode_deflake, full UAT re-walks, and pipeline breaks across multi-surface
 * DWM Mica/blur/shadow and WinUI 3/XAML resize workloads, while allowing up to
 * 8 concurrent early-tiling companion slots per hot fullscreen geometry). */
#define AGXW_G17_JOB_TARGET_CACHE_SLOTS 64u
#define AGXW_G17_JOB_TARGET_CACHE_EXTRA_OBJECTS \
    ((AGXW_G17_JOB_TARGET_CACHE_SLOTS - 1u) * 3u)
/* Parameter buffer (TVB) blocks: 512 KiB each (16 x 32 KiB pages). Default 3
 * blocks (1.5 MiB) preserves offline unit-test placements; production G17
 * sessions request up to 136 blocks (68 MiB, 2,176 pages — fitting cleanly
 * within AGXW_KERNEL_UAT_MAX_MAPPINGS = 512 with 48-slot target-cache and
 * retired-target headroom) so multi-million triangle 3D workloads (e.g.
 * FurMark 2) avoid excessive partial renders while adaptive split_promote_us
 * ensures arbitrary geometry can run partial renders. */
#define AGXW_G17_JOB_PB_BLOCKS_DEFAULT 3u
#define AGXW_G17_JOB_PB_BLOCKS_MAX 136u
#define AGXW_G17_JOB_MAX_USER_OBJECTS \
    (128u + AGXW_G17_JOB_PB_BLOCKS_MAX + AGXW_G17_JOB_RETIRED_TARGETS + \
     AGXW_G17_JOB_TARGET_CACHE_EXTRA_OBJECTS)
#define AGXW_G17_JOB_SNAPSHOTS 5u
#define AGXW_G17_JOB_TRACE_MAGIC UINT32_C(0x4a373147) /* 'G17J' */
/* Version 3 (stage B) appends `waits`; every version 2 field keeps its offset.
 * Decoder: integration/agx-wddm-g17-job/decode-job-trace-v3.c. */
#define AGXW_G17_JOB_TRACE_VERSION 3u
#define AGXW_G17_JOB_TRACE_V2_SIZE 1392u
/* Waits measured in time (stage B, waits design 2a-2c): the graphics queue
 * install, 1.5 s from its doorbell; generation 1 in flight, 200 s from its
 * publication; later generations, 10 s from theirs (the TDR stays the
 * practical bound for both). Backstop details use AGXW_G17_WAIT_BACKSTOP
 * with class AGXW_G17_JOB_WAIT_BACKSTOP_CLASS + the wait. */
enum agxw_g17_job_wait {
    AGXW_G17_JOB_WAIT_INSTALL = 0,
    AGXW_G17_JOB_WAIT_FIRST = 1,
    AGXW_G17_JOB_WAIT_NEXT = 2,
    AGXW_G17_JOB_WAIT_SLOTS = 4
};
#define AGXW_G17_JOB_WAIT_BACKSTOP_CLASS 0x10u
/* Microseconds and counts only, never an address. Maxima are kept for the
 * life of the job; a timeout keeps its last elapsed time. */
struct agxw_g17_job_wait_record {
    uint32_t max_us[AGXW_G17_JOB_WAIT_SLOTS];     /* longest wait that ended with its condition */
    uint32_t timeout_us[AGXW_G17_JOB_WAIT_SLOTS]; /* elapsed at the last expiry, 0 = none */
    uint32_t waits[AGXW_G17_JOB_WAIT_SLOTS];
    uint32_t timeouts[AGXW_G17_JOB_WAIT_SLOTS];
    uint32_t backstops[AGXW_G17_JOB_WAIT_SLOTS];
};
#define AGXW_G17_JOB_SPLIT_MAX_US 2000u

/* What each allocation is for (diagnostics only; every one is retained). */
enum agxw_g17_job_purpose {
    AGXW_G17_JOB_MEM_ROOT = 0,      /* user root, private empty upper root */
    AGXW_G17_JOB_MEM_BUNDLE = 1,    /* one contiguous run of bundle pages */
    AGXW_G17_JOB_MEM_USC = 2,       /* USC directory, free list, blocks */
    AGXW_G17_JOB_MEM_PARAMETER = 3, /* parameter buffer */
    AGXW_G17_JOB_MEM_TARGET = 4,    /* target memory */
    AGXW_G17_JOB_MEM_COMPUTE = 5,   /* compute storage (reserved) */
    AGXW_G17_JOB_MEM_KERNEL = 6,    /* job graph, signals, queues, SKSM rings */
    AGXW_G17_JOB_MEM_HOST = 7       /* CPU-only cached job state & encode scratch */
};

/* Zeroed, physically contiguous, write-combined, never freed. */
struct agxw_g17_job_memory {
    uint8_t *cpu;
    uint64_t physical; /* first 16 KiB page; the rest follow contiguously */
    uint64_t bytes;
};

struct agxw_g17_job_ops {
    void *context;
    /* Return 0 and fill `out` with exactly `bytes` (a multiple of 16 KiB).
     * Nonzero = refused; anything returned in `out` is kept, not freed. */
    int (*allocate)(void *context, uint32_t purpose, uint64_t bytes,
                    struct agxw_g17_job_memory *out);
    /* AGXW_G17_JOB_GPC_PERF: copy the sampled GPC perf-state bits into the
     * fragment descriptor at each draw (items 59-61). */
    uint32_t flags;
    /* Items 64-70: 0 publishes the TA and fragment records together (as
     * before). Nonzero publishes the TA record alone, waits until it was
     * consumed and its end timestamp landed (not for its stamp: the firmware
     * writes both stamps only when the pair completes, item 89), stalls this
     * long (at most AGXW_G17_JOB_SPLIT_MAX_US) for the firmware's TA
     * bookkeeping, then publishes the fragment record. */
    uint32_t split_delay_us;
    /* 0.19.20.0 (FAILURE-MODES-g17-compute.md N2): copy `bytes` (1..48) of
     * client memory at `physical`, all inside one 16 KiB page, into `out`;
     * 0 on success. The compute check reads the stream words through it, at
     * the PAs the job's VM translates them to. NULL: every compute is
     * refused (step WORDS, AGXW_G17_JOB_COMPUTE_WORDS_UNREADABLE). */
    int (*read_physical)(void *context, uint64_t physical, void *out, uint32_t bytes);
    /* Parameter buffer block count (512 KiB per block). 0 selects
     * AGXW_G17_JOB_PB_BLOCKS_DEFAULT (3 = 1.5 MiB); nonzero must be in
     * [AGXW_G17_JOB_PB_BLOCKS_DEFAULT, AGXW_G17_JOB_PB_BLOCKS_MAX]. */
    uint32_t pb_block_count;
    /* Adaptive split-to-paired promotion threshold in microseconds. When
     * split_delay_us != 0 and TA is still running after this elapsed time
     * (with outer consumers caught up to outer_head), publish the fragment
     * record immediately so M5 firmware can run partial renders on TVB OOM
     * instead of deadlocking waiting for queue 11. 0 disables promotion
     * (strict split semantics for offline tests). */
    uint32_t split_promote_us;
    /* Maximum concurrent same-VM paired render generations in flight on the
     * hardware ring (1..AGXW_G17_JOB_MAX_INFLIGHT). 0 selects the compile-time
     * maximum (AGXW_G17_JOB_MAX_INFLIGHT); 1 runs strictly solo on slot 0. */
    uint32_t max_inflight;
    /* Low byte of the work doorbell (priority << 2 | pipe). 0 keeps the M5
     * form 0xa (priority 2, pipe 2); otherwise 0x8..0xb (priority 2, any pipe),
     * anything else is refused at the open. */
    uint32_t doorbell_low;
};
#define AGXW_G17_JOB_GPC_PERF 0x1u
/* Item 87: allocate only ever returns memory that is already zero and was
 * neither mapped nor written since it was zeroed; the job does not zero it
 * again. Without the flag every allocation is zeroed here (mapped.rs). */
#define AGXW_G17_JOB_ZEROED 0x2u
/* Item 91 (render-start A12), bring-up only: with this flag, and only in a
 * build compiled with AGXW_G17_BRINGUP_UNSAFE_HANDOFF, agxw_g17_job_rebind
 * does not require agxw_g17_job_scrub. That is 0.19.12.0's hand-off: the
 * next VM inherits the previous one's driver objects as they are. Any other
 * build ignores the flag and always requires the scrub. The WDDM driver sets
 * it from the admin-only driver-key DWORD AgxwHandoffUnsafeNoScrub. */
#define AGXW_G17_JOB_UNSAFE_NO_SCRUB 0x4u
/* Skip live SGX core MMIO readback (SGX + 0x21168..) inside fault(). After a
 * 10 s timeout GFX1 idle power-gating can clock-gate the SGX core block while
 * PMGR power registers still read 0xff, turning a CPU read of SGX + 0x21168
 * into an unrecoverable synchronous external abort. In-memory postmortem
 * capture (descriptors, scheduler, signals, queues, event rings) still runs. */
#define AGXW_G17_JOB_NO_LIVE_SGX_READ 0x8u

/* The operator-armed digests. bundle_sha256 is checked before anything is
 * allocated; success requires the read-back RGBA to hash to output_sha256
 * (the J813 Linux hardware output: agxw_g17_triangle_rgba_sha256). */
struct agxw_g17_job_expect {
    uint8_t bundle_sha256[32];
    uint8_t output_sha256[32];
};

enum agxw_g17_job_stage {
    AGXW_G17_JOB_STAGE_NONE = 0,
    AGXW_G17_JOB_STAGE_ADMIT,
    AGXW_G17_JOB_STAGE_BUNDLE,
    AGXW_G17_JOB_STAGE_USER_VM,
    AGXW_G17_JOB_STAGE_USER_PAGES,
    AGXW_G17_JOB_STAGE_TRANSLATE,
    AGXW_G17_JOB_STAGE_CONTEXT,
    AGXW_G17_JOB_STAGE_USC,
    AGXW_G17_JOB_STAGE_PARAMETER_BUFFER,
    AGXW_G17_JOB_STAGE_TARGET,
    AGXW_G17_JOB_STAGE_COMPUTE_STORAGE,
    AGXW_G17_JOB_STAGE_VALIDATE,
    AGXW_G17_JOB_STAGE_JOB_GRAPH,
    AGXW_G17_JOB_STAGE_QUEUES,
    AGXW_G17_JOB_STAGE_ATTACH,
    /* ---- published: failures from here fault the session ---- */
    AGXW_G17_JOB_STAGE_INSTALL,
    AGXW_G17_JOB_STAGE_INSTALL_POLL,
    AGXW_G17_JOB_STAGE_PUBLISH,
    AGXW_G17_JOB_STAGE_DRAW_POLL,
    AGXW_G17_JOB_STAGE_READBACK,
    AGXW_G17_JOB_STAGE_ORACLE,
    AGXW_G17_JOB_STAGE_DONE,
    /* 0.19.20.0: a compute (queue 12) on the retained job, after a render. */
    AGXW_G17_JOB_STAGE_COMPUTE_INSTALL,      /* 22: queue-12 objects, install record, doorbell */
    AGXW_G17_JOB_STAGE_COMPUTE_INSTALL_POLL, /* 23: up to 1 s */
    AGXW_G17_JOB_STAGE_COMPUTE_DISPATCH,     /* 24: stage, dispatch record, doorbell */
    AGXW_G17_JOB_STAGE_COMPUTE_POLL,         /* 25: up to 10 s */
    AGXW_G17_JOB_STAGE_COMPUTE_DONE          /* 26 */
};

enum agxw_g17_job_result {
    AGXW_G17_JOB_OK = 0,
    AGXW_G17_JOB_ERR_ARGUMENT = -1,
    AGXW_G17_JOB_ERR_STATE = -2,
    AGXW_G17_JOB_ERR_BUNDLE = -3,
    AGXW_G17_JOB_ERR_ALLOCATION = -4,
    AGXW_G17_JOB_ERR_MAPPING = -5,
    AGXW_G17_JOB_ERR_TRANSLATE = -6,
    AGXW_G17_JOB_ERR_ENCODE = -7,
    AGXW_G17_JOB_ERR_BUSY = -8,
    AGXW_G17_JOB_ERR_TIMEOUT = -9,
    AGXW_G17_JOB_ERR_FIRMWARE = -10, /* poll/send error; detail = boot status */
    AGXW_G17_JOB_ERR_ORACLE = -11,
    AGXW_G17_JOB_ERR_OUTPUT_HASH = -12,
    /* 0.19.20.0: a compute refused in the ENOTSUPP class (prior, profile,
     * stream length or words, session): Mesa drops the batch, the session
     * continues. Nothing written. */
    AGXW_G17_JOB_ERR_UNSUPPORTED = -13,
    /* The firmware halted the GPU and waits for the host: nothing is faulted,
     * everything in flight is kept. agxw_g17_job_recover() resets the GPU, or
     * agxw_g17_job_fail_stop() gives the session up. */
    AGXW_G17_JOB_ERR_HALTED = -14
};

/* User-VM placements, in this order in agxw_g17_job_trace.placements. */
enum agxw_g17_job_placement {
    AGXW_G17_JOB_AT_USC_DIRECTORY = 0,
    AGXW_G17_JOB_AT_USC_FREELIST,
    AGXW_G17_JOB_AT_USC_BLOCK_FIRST,
    AGXW_G17_JOB_AT_USC_BLOCK_LAST,
    AGXW_G17_JOB_AT_PB_BLOCK0,
    AGXW_G17_JOB_AT_PB_BLOCK1,
    AGXW_G17_JOB_AT_PB_BLOCK2,
    AGXW_G17_JOB_AT_PAGE_LIST,
    AGXW_G17_JOB_AT_METRICS,
    AGXW_G17_JOB_AT_SCENE,
    AGXW_G17_JOB_AT_DISCARD,
    AGXW_G17_JOB_AT_TARGET,
    AGXW_G17_JOB_AT_HEAPMETA,
    AGXW_G17_JOB_AT_TPC,
    AGXW_G17_JOB_AT_DEFLAKE,
    AGXW_G17_JOB_AT_TA_STATUS,
    AGXW_G17_JOB_AT_FRAGMENT_STATUS,
    AGXW_G17_JOB_AT_AUXILIARY,
    AGXW_G17_JOB_AT_COMPUTE,
    AGXW_G17_JOB_PLACEMENTS
};

/* Kernel object physical bases, in this order in kernel_physical. */
enum agxw_g17_job_kernel_object {
    AGXW_G17_JOB_K_GRAPH = 0,
    AGXW_G17_JOB_K_SIGNALS,
    AGXW_G17_JOB_K_QUEUES,
    AGXW_G17_JOB_K_JOB_LIST,
    AGXW_G17_JOB_K_ENTRIES_TA,
    AGXW_G17_JOB_K_ENTRIES_FRAGMENT,
    AGXW_G17_JOB_KERNEL_OBJECTS
};

/* Snapshot slots for the counter/registration arrays below. */
enum agxw_g17_job_snapshot {
    AGXW_G17_JOB_SNAP_BEFORE_INSTALL = 0,
    AGXW_G17_JOB_SNAP_FIRST_INSTALL_POLL,
    AGXW_G17_JOB_SNAP_INSTALLED,
    AGXW_G17_JOB_SNAP_BEFORE_DRAW,
    AGXW_G17_JOB_SNAP_FINAL
};

/* Fixed-width record for a registry blob. Counters: outer = CL_2 consumers
 * A, B and host producer; inner = per stage (TA, fragment) pointers +0,
 * +0x30, +0x40; progress = signals submitted, A10, B10, A11, B11. */
struct agxw_g17_job_trace {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t stage;
    uint32_t failed_stage; /* 0 when no failure */
    int32_t status;        /* first failure (agxw_g17_job_result) */
    uint64_t detail;
    uint32_t published;
    uint32_t faulted;
    uint32_t retained;
    uint32_t quarantined;
    uint32_t context_id;
    uint32_t bundle_pages;
    uint32_t bundle_runs;
    uint32_t user_mappings;
    uint32_t kernel_mappings;
    uint32_t doorbells;
    uint32_t install_polls;
    uint32_t draw_polls;
    uint32_t outer_head;
    uint32_t unsolicited; /* application-endpoint messages seen by role 0 */
    uint32_t oracle_passed;
    uint32_t output_matches;
    uint32_t oracle[4]; /* foreground, background, unexpected, wrong */
    uint32_t allocations;
    uint32_t reserved0;
    uint32_t outer[AGXW_G17_JOB_SNAPSHOTS][3];
    uint32_t inner[AGXW_G17_JOB_SNAPSHOTS][6];
    uint32_t progress[AGXW_G17_JOB_SNAPSHOTS][5];
    uint32_t scheduler[2]; /* completed (+0xc), linked (+0x94), final */
    uint32_t pb_descriptor[4];
    uint64_t ttbat[2]; /* TTBAT[5] as published (ttb0, ttb1) */
    uint64_t user_root;
    uint64_t empty_root;
    uint64_t allocated_bytes;
    uint64_t placements[AGXW_G17_JOB_PLACEMENTS];
    uint64_t kernel_physical[AGXW_G17_JOB_KERNEL_OBJECTS];
    uint64_t registration[AGXW_G17_JOB_SNAPSHOTS][2][5];
    uint64_t scheduler_pointer[AGXW_G17_JOB_SNAPSHOTS][2];
    uint64_t control[AGXW_G17_JOB_SNAPSHOTS][2];
    uint64_t uma_descriptor[4];
    uint64_t job_list[2]; /* final */
    uint64_t signalled[2]; /* final */
    uint64_t unsolicited_message; /* last application-endpoint message */
    uint8_t bundle_sha256[32];
    uint8_t output_sha256[32];
    /* Item 68 (version 2): split publication of generation 1, 0 when paired. */
    uint32_t split_delay_us;
    uint32_t split_polls;       /* polls until the TA record was consumed and timed */
    uint64_t split_ta_end;      /* TA end timestamp seen by the wait */
    uint64_t split_counters[2]; /* counter at the TA and at the fragment doorbell */
    /* version 3 */
    struct agxw_g17_job_wait_record waits;
};

/* Diagnosis copy taken once, after a failure past publication and after both
 * CPUs were asked to stop (items 39-42). The image's oracle counts and hash
 * live here, never in the trace, so a failed run cannot look like success. */
#define AGXW_G17_JOB_POSTMORTEM_MAGIC UINT32_C(0x50373147) /* 'G17P' */
#define AGXW_G17_JOB_POSTMORTEM_VERSION 4u
/* Firmware views read in the post-mortem (Linux capture-m5-linux-compute-state.py). */
enum agxw_g17_job_view {
    AGXW_G17_JOB_VIEW_EVENT_STATE = 0, /* 0xfffffc20c0788000 + 0x2614, 0x80 */
    AGXW_G17_JOB_VIEW_EVENT_RING0,     /* 0xfffffc20c07e8000 + n * 0x28000, 0x400 */
    AGXW_G17_JOB_VIEW_EVENT_RING1,
    AGXW_G17_JOB_VIEW_EVENT_RING2,
    AGXW_G17_JOB_VIEW_EVENT_RING3,
    AGXW_G17_JOB_VIEW_RECOVERY,        /* 0xfffffc20001c0000, 0x80 */
    AGXW_G17_JOB_VIEW_CLASSIFIER,      /* 0xfffffc20c0793c80, 0x80 */
    AGXW_G17_JOB_VIEW_STATUS_B,        /* 0xfffffc2000020340, 0x5000 */
    AGXW_G17_JOB_VIEWS
};
struct agxw_g17_job_postmortem {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t taken;
    uint32_t oracle[4]; /* retained image: foreground, background, unexpected, wrong */
    uint8_t image_sha256[32];
    uint8_t scheduler[0x200];
    uint8_t ta_descriptor[0x9c0];
    uint8_t fragment_descriptor[0x2240];
    uint8_t timestamps[0x400];
    uint8_t signals[3][0x40]; /* submitted, stamps A, stamps B */
    uint8_t job_list[0x40];
    uint8_t control[0x100];
    uint8_t queue_pointers[2][0x80];
    uint8_t queue_items[2][0x100];
    uint8_t entries[2][0x200];
    uint8_t ta_status[0x400];
    uint8_t fragment_status[0x400];
    /* v2 */
    uint64_t draw_counter;    /* ops->counter at the draw doorbell */
    uint64_t failure_counter; /* ops->counter when the failure was taken */
    uint64_t clock_virtual;   /* adjacent reads, filled by the platform */
    uint64_t clock_physical;
    int32_t view_status[AGXW_G17_JOB_VIEWS]; /* 0 copied, else the failing page index + 1 */
    uint32_t reserved;
    uint8_t event_state[0x80];
    uint8_t event_ring[4][0x400];
    uint8_t recovery[0x80];
    uint8_t classifier[0x80];
    uint8_t status_b[0x5000];
    uint8_t data_124000[0xc000]; /* firmware DATA 0x124000..0x130000 (view - 0x4c000) */
    uint8_t data_177000[0x2000]; /* firmware DATA 0x177000..0x179000 */
    /* v3: job-graph PM and USC state (Linux graphics-pm-state / -usc-state) */
    uint8_t pm_state[0x400];
    uint8_t usc_state[0x400];
    /* v4: the registers read live at the failure, before the stop (62-63). */
    struct agxw_g17_stopped_regs live;
};

/* One generation of the repeated job (items 51-58). 0.19.21.0
 * (FAILURE-MODES-g17-compute.md O): a ring of the last 64 render
 * generations. Generation g's record is slot (g - 1) % 64, taken when g is
 * begun (g - 64 retired long before: one generation is in flight at a time);
 * compute keeps none. Generations run to 0xffffff, as Linux. */
#define AGXW_G17_JOB_GENERATIONS 64u
struct agxw_g17_job_generation {
    uint32_t generation;
    int32_t status;           /* agxw_g17_job_result */
    uint32_t polls;
    uint32_t oracle_passed;
    uint32_t output_matches;
    uint32_t perf_updates;    /* GFX1 0x3000209 records while it ran */
    uint32_t perf_state;      /* last state argument seen (0xffffffff: none) */
    uint32_t perf_events_21d; /* GFX1 0x300021d records while it ran */
    uint64_t draw_counter;
    uint64_t done_counter;
    uint32_t gpc_control; /* raw SGX 0xe0141c sampled before this draw */
    uint32_t gpc_map;     /* raw SGX 0xe01480 */
    /* Item 68: split publication of this draw (zero when paired). */
    uint32_t split_polls;
    uint32_t tib_blocks; /* 0.19.19.0: the tib_blocks its descriptors encode */
    uint64_t split_ta_end;
    uint64_t fragment_counter; /* counter at the fragment doorbell */
};

/* A user-VM driver object: VA, size, trailing unmapped guard pages. */
struct agxw_g17_job_object {
    uint64_t va;
    uint64_t bytes;
    uint32_t guards;
    uint32_t flags;  /* AGXW_G17_BUNDLE_RO / _RW for bundle runs, else RW */
    uint32_t mapped; /* 1 once its leaves are in the user VM (never removed) */
    uint32_t reserved;
    struct agxw_g17_job_memory memory;
};

/* 0.19.18.0 (FAILURE-MODES-refusal-evidence.md): what the last command check
 * found, kept apart from the trace (item 75: a refusal leaves no trace).
 * agxw_g17_job_submit clears it on entry; only the check (translate and the
 * five comparisons, or open's translate) fills it. The job core never reads
 * it. */
enum agxw_g17_job_mismatch {
    AGXW_G17_JOB_MISMATCH_NONE = 0,
    AGXW_G17_JOB_MISMATCH_WIDTH = 1,
    AGXW_G17_JOB_MISMATCH_HEIGHT = 2,
    AGXW_G17_JOB_MISMATCH_LAYERS = 3,
    AGXW_G17_JOB_MISMATCH_UTILE_CONFIG = 4,
    AGXW_G17_JOB_MISMATCH_TIB_BLOCKS = 5
};
#define AGXW_G17_JOB_COMPARED 5u
#define AGXW_G17_JOB_CHECK_USC 5u /* translate_to's own check: the USC sizes */
/* Maximum single-sample tib_blocks admitted per render submit.
 * M5 (G17G) has 64 KiB on-chip tilebuffer capacity:
 * AGXW_G17_TRANSLATE_TILE_CAPACITY (65536) / 2048 = 32 blocks covers wide
 * MRT/HDR passes (up to 64 B/sample at 32x32, 128 B/sample at 32x16); +0x1fb0
 * encodes sample_size_B (min 8) in encode_descriptors_slot(). */
#define AGXW_G17_JOB_TIB_BLOCKS_MAX 32u
/* 0.19.20.0 (FAILURE-MODES-g17-compute.md N): a compute refusal's evidence has
 * job_check AGXW_G17_JOB_CHECK_COMPUTE and one of these in detail.step (the
 * render translator's steps are 0..6). command[] = stream base, stream end,
 * flags | sampler_count << 32, the refused word's byte offset (framing: vdm |
 * cdm << 16 | size << 32), the refused word; retained[] = last retired render
 * generation, last retired compute generation, outer head, queue-12 owner, 0;
 * compared 0; the covers() fields as for render. */
#define AGXW_G17_JOB_CHECK_COMPUTE 6u
enum agxw_g17_job_compute_step {
    AGXW_G17_JOB_COMPUTE_STEP_PARSE = 8,      /* agxw_g17_parse_compute_command: EINVAL */
    AGXW_G17_JOB_COMPUTE_STEP_PRIOR = 9,      /* nonzero prior_vdm / prior_cdm: ENOTSUPP */
    AGXW_G17_JOB_COMPUTE_STEP_ADMIT = 10,     /* drm.rs: profile, stream > 48: ENOTSUPP */
    AGXW_G17_JOB_COMPUTE_STEP_TRANSLATE = 11, /* translate_compute_command: EINVAL */
    AGXW_G17_JOB_COMPUTE_STEP_WORDS = 12,     /* the KMD's stream-word check: ENOTSUPP */
    AGXW_G17_JOB_COMPUTE_STEP_SESSION = 13,   /* session gate, queue-12 install check */
    AGXW_G17_JOB_COMPUTE_STEP_FRAMING = 14,   /* miniport: header size or barriers: EINVAL */
    AGXW_G17_JOB_COMPUTE_STEP_NO_RENDER = 15  /* miniport: no render job yet: ENOTSUPP */
};
/* translate_status of the KMD's own compute checks (otherwise the port's). */
#define AGXW_G17_JOB_COMPUTE_WORDS_SHAPE 0x4000      /* stream neither 48 nor 8 bytes */
#define AGXW_G17_JOB_COMPUTE_WORDS_BAD 0x4100        /* | index of the first word not the shape's */
#define AGXW_G17_JOB_COMPUTE_WORDS_UNREADABLE 0x4200 /* EINVAL class */
#define AGXW_G17_JOB_COMPUTE_SESSION 0x5000          /* | agxw_g17_compute_session_admit's errno */
#define AGXW_G17_JOB_COMPUTE_INSTALL 0x5100          /* | agxw_g17_compute_install_check's errno */
#define AGXW_G17_JOB_COMPUTE_FRAMING_SIZE 0x6001     /* miniport; barriers: BARRIER_FUTURE */
#define AGXW_G17_JOB_COMPUTE_NO_RENDER 0x7000        /* miniport */
/* The admitted stream shapes (N2): one direct launch, its barrier and the
 * terminator; or a flush and the terminator. */
#define AGXW_G17_JOB_COMPUTE_STREAM_DISPATCH 48u
#define AGXW_G17_JOB_COMPUTE_STREAM_FLUSH 8u
#define AGXW_G17_JOB_COMPUTE_STREAM_MAX 65536u
struct agxw_g17_job_refusal {
    int32_t status;           /* 0, or AGXW_G17_JOB_ERR_TRANSLATE: the check refused */
    int32_t translate_status; /* agxw_g17_translate_render's (0: it accepted) */
    uint32_t job_check;       /* AGXW_G17_JOB_CHECK_USC, else 0 */
    uint32_t mismatch;        /* the first enum agxw_g17_job_mismatch */
    uint32_t mismatch_mask;   /* bit (id - 1) per mismatching parameter */
    uint32_t compared;        /* 1: the comparisons ran (submit, translator accepted) */
    /* width, height, layers, utile_config, tib_blocks: retained, and the
     * command's when the translator accepted it. */
    uint64_t retained[AGXW_G17_JOB_COMPARED];
    uint64_t command[AGXW_G17_JOB_COMPARED];
    struct agxw_g17_translate_detail detail;
};

/* Wave D: depth-16 same-VM on-chip hardware pipelining FIFO (matches MAX_COMMANDS = 16). */
#define AGXW_G17_JOB_MAX_INFLIGHT 16u
struct agxw_g17_job_inflight_entry {
    uint32_t generation;
    uint32_t phase;       /* AGXW_G17_JOB_PHASE_* */
    uint32_t polls;
    uint32_t checked;     /* an expectation was given (test path) */
    uint32_t target_slot; /* active target-geometry cache slot (0..7) */
    uint32_t reserved_if;
    uint64_t tag;
    uint64_t since;       /* ops counter at this generation's publication */
    struct agxw_g17_job_expect expect;
};

/* Wave 5C: per-geometry cached target metadata & extra slot objects.
 * Slot 0 backing lives directly in job->target / job->tpc / job->deflake so
 * boot-test placements and memory plans remain bit-identical. */
struct agxw_g17_target_cache_meta {
    uint32_t valid;
    uint32_t width;
    uint32_t height;
    uint16_t layers;
    uint16_t reserved;
    uint64_t utile_config;
    uint64_t layermeta_offset;
    uint64_t heapmeta_offset;
    uint64_t last_use;
};
struct agxw_g17_target_cache_extra {
    struct agxw_g17_job_object target;
    struct agxw_g17_job_object tpc;
    struct agxw_g17_job_object deflake;
};

/* 26B123 queue-registration evidence (AgxwC26Locator, little-endian, 0x58 bytes).
 * The 25G76 replay reads the firmware's registration table at fixed DATA offsets;
 * the 26B123 DATA (0xc0000 bytes) keeps it elsewhere. Once the firmware has
 * written a queue's control words (its install witness), the DATA is scanned
 * once for that queue's ring addresses and the scheduler pointer. */
#define AGXW_G17_JOB_C26_MAGIC UINT32_C(0x43323631) /* "C261" */
#define AGXW_G17_JOB_C26_UNKNOWN UINT32_C(0xffffffff)
#define AGXW_G17_JOB_C26_SCANS_MAX 4u
enum agxw_g17_job_c26_flag {
    AGXW_G17_JOB_C26_ACTIVE = 1u << 0,          /* the job runs the 26B123 layouts */
    AGXW_G17_JOB_C26_RENDER_WITNESS = 1u << 1,  /* queues 10/11 control words written */
    AGXW_G17_JOB_C26_COMPUTE_WITNESS = 1u << 2, /* queue 12 control words written */
    AGXW_G17_JOB_C26_REG_FOUND = 1u << 3,       /* registration slot located */
    AGXW_G17_JOB_C26_SCHED_FOUND = 1u << 4,     /* scheduler pointer located */
    AGXW_G17_JOB_C26_SYNTH_RENDER = 1u << 5,    /* render install taken on the witness alone */
    AGXW_G17_JOB_C26_SYNTH_COMPUTE = 1u << 6,   /* compute install taken on the witness alone */
    AGXW_G17_JOB_C26_SCAN_EXHAUSTED = 1u << 7   /* AGXW_G17_JOB_C26_SCANS_MAX scans found nothing */
};
struct agxw_g17_job_c26 {
    uint32_t magic;
    uint32_t flags;
    uint32_t data_bytes;  /* the DATA view size the job admitted */
    uint32_t outer_ring;  /* work channel 8 ring offset in the shared cluster */
    uint32_t reg_base;    /* DATA offset of registration slot 0, or UNKNOWN */
    uint32_t reg_qid;     /* the queue whose slot located it */
    uint32_t sched_base;  /* DATA offset of scheduler pointer 0, or UNKNOWN */
    uint32_t sched_qid;
    uint32_t scans;
    uint32_t doorbell_low; /* low 32 bits of the doorbell the job rings */
    uint64_t slot[5];      /* the located slot as the firmware wrote it */
    uint64_t scheduler;    /* the located scheduler pointer */
};
_Static_assert(sizeof(struct agxw_g17_job_c26) == 0x58, "AgxwC26Locator layout");

/* agxw_g17_job_recover(): counters since the job opened, and the last run. The
 * generations [first, last] were ended by a GPU reset: they are retired, but
 * their scheduler words never reach the state a finished job leaves. */
struct agxw_g17_job_recovery {
    uint32_t attempts;
    uint32_t completed;
    uint32_t failed;
    uint32_t refused;
    uint32_t repeats;        /* halted again before the queues stood at their targets */
    int32_t last_status;
    uint32_t ended_draws;
    uint32_t ended_computes;
    uint32_t settle_us;
    uint32_t graphics_first, graphics_last;
    uint32_t compute_first, compute_last;
    uint32_t targets[3];     /* queues 10, 11, 12 */
    uint32_t outer[3];       /* after the reset */
    uint32_t inner[2][3];    /* after the reset */
    uint32_t compute[3];     /* after the reset */
    uint64_t list[2];        /* the job lists' first word after the reset */
    uint64_t pool_submitted; /* shader pool stages counted at the halt */
    uint64_t pool_completed[2]; /* finished ones, at the halt and after the reset */
    uint64_t targets_cleared;   /* target slots whose render a reset ended */
};

struct agxw_g17_job {
    struct agxw_g17_job_ops ops;
    struct agxw_g17_boot *boot;
    const uint8_t *gfx_data;
    struct agxw_kernel_uat_mapper user_mapper;
    struct agxw_g17_job_memory user_root;
    struct agxw_g17_job_memory empty_root;
    struct ntasi_agx_uat_path_snapshot journal[AGXW_G17_JOB_JOURNAL];
    uint64_t pages[AGXW_G17_JOB_JOURNAL];
    struct agxw_g17_job_object runs[AGXW_G17_JOB_MAX_RUNS];
    uint32_t run_count;
    uint32_t context;
    struct agxw_g17_job_object usc_directory, usc_freelist, usc_blocks[19];
    struct agxw_g17_job_object pb_blocks[AGXW_G17_JOB_PB_BLOCKS_MAX], page_list, metrics, scene, discard;
    struct agxw_g17_job_object target, tpc, deflake, ta_status, fragment_status, auxiliary;
    struct agxw_g17_job_object compute;
    struct agxw_g17_job_object retired_targets[AGXW_G17_JOB_RETIRED_TARGETS];
    uint32_t retired_target_count;
    uint32_t target_cache_count;
    uint32_t active_target_slot;
    uint32_t reserved_target_cache;
    struct agxw_g17_target_cache_meta target_cache[AGXW_G17_JOB_TARGET_CACHE_SLOTS];
    struct agxw_g17_target_cache_extra target_cache_extra[AGXW_G17_JOB_TARGET_CACHE_SLOTS - 1u];
    uint64_t target_cache_use_seq;
    uint64_t target_cache_hits;
    uint64_t target_cache_misses;
    uint64_t target_cache_collision_mask;
    uint64_t target_cache_no_companion_mask;
    uint64_t layermeta_offset;
    uint64_t heapmeta_offset;
    uint64_t compact_next, auxiliary_next;
    struct agxw_g17_job_memory graph, signals, queues, job_list, entries[2];
    struct agxw_g17_render_parameters parameters;
    struct agxw_g17_render_controls controls;
    uint64_t usc_required[2];
    uint32_t outer_head;
    uint8_t attempted;
    uint8_t published;
    uint8_t faulted;
    uint8_t succeeded;
    struct agxw_g17_job_trace trace;
    /* Generation N (items 51-58): generation 1's encoded descriptors and
     * scene record, the last completed generation and per-generation results. */
    uint8_t descriptor_template[0x8000];
    uint8_t scene_template[0x80];
    uint32_t generation;
    uint32_t generation_count; /* valid slots of the ring: min(newest begun, 64) */
    struct agxw_g17_job_generation generations[AGXW_G17_JOB_GENERATIONS];
    struct agxw_g17_job_postmortem postmortem;
    uint8_t rgba[AGXW_G17_TRIANGLE_BYTES];
    /* Items 78-83: the VM the job maps into (its own user_mapper, or a
     * device VM owned by the caller, whose owner publishes TTBAT). */
    struct agxw_kernel_uat_mapper *vm;
    uint8_t external_vm;
    uint64_t vm_ttb[2];
    /* Items 71-77: the generation in flight between submit and retirement. */
    uint32_t inflight_generation; /* 0 = none */
    uint32_t inflight_phase;      /* AGXW_G17_JOB_PHASE_* */
    uint32_t inflight_polls;      /* service calls so far */
    uint32_t inflight_checked;    /* an expectation was given (test path) */
    uint64_t inflight_tag;
    uint64_t inflight_since;      /* ops counter at the generation's publication (stage B) */
    struct agxw_g17_job_expect inflight_expect;
    /* Item 75: a submitted command's translation, checked before any write. */
    struct agxw_g17_render_parameters next_parameters;
    struct agxw_g17_render_controls next_controls;
    struct agxw_g17_render_parameters next_profile; /* the reference profile, per translation */
    struct agxw_g17_render_controls next_profile_controls;
    uint64_t next_usc_required[2];
    /* Item 90: hand-offs to later device VMs (agxw_g17_job_rebind). */
    uint32_t handoffs;
    uint8_t needs_command; /* the next generation must bring its own command */
    uint8_t scrubbed;      /* item 91: scrubbed since the last alias into a VM */
    uint8_t reserved_handoff[2];
    uint64_t handoff_detail; /* why the last rebind was refused (VA or check), else 0 */
    /* Item 91: hand-off scrubs (agxw_g17_job_scrub). */
    uint32_t scrubs;
    uint32_t reserved_scrub;
    uint64_t scrub_bytes;  /* driver-object bytes the last scrub zeroed */
    uint64_t scrub_detail; /* why the last scrub was refused, else 0 */
    /* 0.19.18.0: the last command check's evidence (see above), and the
     * client VM's covers() for the refusal replay (agxw_g17_job_check_command
     * sets it for its call only; NULL: the job's own VM walk). */
    struct agxw_g17_job_refusal refusal;
    int (*vm_covers)(void *context, uint64_t va, uint64_t size, int write);
    void *vm_covers_context;
    /* 0.19.20.0 (FAILURE-MODES-g17-compute.md N3): queue 12, built at the
     * first compute after a retired render and kept until reboot: descriptor
     * (with the DESC_LOW alias), entry ring (ENTRY_LOW alias), signals, graph
     * and list at the agxw_agx3_compute.h VAs. A compute in flight uses
     * inflight_generation (its compute generation), inflight_tag and the
     * COMPUTE phases, so nothing else publishes or hands the job off. */
    struct agxw_g17_job_memory compute_descriptor, compute_entry, compute_signals, compute_graph,
        compute_list, compute_desc_ring;
    struct agxw_g17_translated_compute compute_command; /* the last command the check admitted */
    uint32_t compute_generation; /* last retired compute generation (0 = none) */
    uint32_t compute_owner;      /* 1 from the first queue-12 mapping on (one owner per boot) */
    uint32_t compute_installed;  /* 1 once the install retired */
    uint32_t compute_polls;      /* service calls in the compute phase in flight */
    uint64_t compute_since;      /* ops counter at that phase's doorbell */
    uint8_t word_scan_buf[4096]; /* scratch buffer for 4 KiB linear CDM stream validation */
    uint32_t compute_submits;    /* computes published */
    uint32_t compute_retired;    /* computes retired */
    uint32_t common_ready;      /* real context/USC/storage/control owner */
    uint32_t graphics_prepared; /* PB/target/descriptors exist */
    uint32_t graphics_ready;    /* both graphics installs acknowledged */
    /* Wave 3: immutable queue 10/11 registration verified at install() (cleared
     * on fault), and single-shot cached command validation from
     * agxw_g17_job_prepare_graphics() for the immediately following submit(). */
    uint8_t queues_installed;
    uint8_t prepared_valid;
    uint8_t prepared_pipelined;
    uint8_t compute_prepared_valid;
    uint8_t checked_valid;
    uint32_t prepared_generation;
    const void *prepared_command;
    size_t prepared_command_bytes;
    const struct agxw_kernel_uat_mapper *prepared_vm;
    const void *checked_command;
    size_t checked_bytes;
    const struct agxw_kernel_uat_mapper *checked_vm;
    const void *compute_prepared_payload;
    size_t compute_prepared_bytes;
    const struct agxw_kernel_uat_mapper *compute_prepared_vm;
    struct agxw_g17_translated_compute compute_prepared;
    uint8_t compute_reg_valid;
    uint8_t sample_size;
    uint8_t next_sample_size;
    uint8_t reserved_compute_reg;
    struct agxw_g17_compute_registration compute_reg_cached;
    uint8_t compute_desc_staging[AGXW_G17_COMPUTE_DESCRIPTOR_BYTES];
    /* Heap-resident scratch buffers for collect/scrub/rebind object census so
     * raising AGXW_G17_JOB_PB_BLOCKS_MAX adds zero bytes to kernel stacks. */
    struct agxw_g17_job_object *scratch_objects[AGXW_G17_JOB_MAX_USER_OBJECTS];
    uint8_t scratch_obj_state[AGXW_G17_JOB_MAX_USER_OBJECTS];
    /* Wave 5 (Option 2A): depth-8 same-VM on-chip hardware pipelining ring.
     * Slot 0 descriptors remain in graph [0..0x8000); slots 1..7 live in
     * desc_ring (7 * 32 KiB = 224 KiB at JOB_HIGH + 0x90000 / JOB_LOW + 0x40000).
     * inflight[] is a FIFO of active hardware generations; inflight_generation /
     * inflight_phase / ... stay mirrored to the oldest in-flight entry (head). */
    struct agxw_g17_job_memory desc_ring;
    struct agxw_g17_job_inflight_entry inflight[AGXW_G17_JOB_MAX_INFLIGHT];
    uint32_t inflight_head;
    uint32_t inflight_tail;
    uint32_t inflight_count;
    uint32_t submitted_generation;
    uint32_t compute_submitted_generation;
    uint32_t template_slot;
    /* Opaque G15C 26B123 job/queue/pool runtime state (allocated via ops->allocate
     * when boot->config.is_g15c != 0; NULL on J813 G17). */
    void *g15;
    /* Opaque J715 G16G job state (core/agxw_g16_job.c; allocated via ops->allocate
     * when boot->config.g16 != NULL). */
    void *g16;
    /* Opaque J313 T8103 G13G 26B131 (g14_v27_2) job/PB/unit runtime state
     * (allocated via ops->allocate when boot->config.is_g14_v27_2 != 0). */
    void *g14;
    /* Opaque J804/J873 T8152 M6 G18G (26A428/26B123) job/UMA/PB runtime state
     * (allocated via ops->allocate when boot->config.is_g18g != 0). */
    void *g18;
    /* Opaque T6040/T6041 M4 Pro/Max G16S/G16C (single-ASC merged-root + HAL200 DUAL)
     * job/PB/queue runtime state (allocated when boot->config.is_g16x != 0). */
    void *g16x;
    /* G17G on GPU firmware 26B123 (AGXW_G17_PROFILE_26B123): where the firmware's
     * queue registration table was found in its DATA, persisted as AgxwC26Locator. */
    struct agxw_g17_job_c26 c26;
    /* Opt-in batched doorbell: while defer_doorbell != 0 (and split_delay == 0),
     * agxw_g17_job_submit_ex queues outer ring records and sets doorbell_pending
     * instead of ringing the ASC MMIO doorbell per command; the caller invokes
     * agxw_g17_job_flush_doorbell once after the contiguous burst completes. */
    uint8_t defer_doorbell;
    uint8_t doorbell_pending;
    uint8_t barriers_valid;
    uint8_t reserved_barriers;
    uint16_t vdm_barrier;
    uint16_t cdm_barrier;
    uint32_t render_flags;
    uint32_t next_render_flags;
    uint64_t early_tiling_no_barrier;
    uint64_t early_tiling_slot_barrier;
    struct agxw_g17_job_recovery recovery;
    uint32_t graphics_rearm; /* a reset ended the last draws: the next one registers its queues again */
};

enum agxw_g17_job_phase {
    AGXW_G17_JOB_PHASE_NONE = 0,
    AGXW_G17_JOB_PHASE_TA = 1,  /* split: only the TA record is published */
    AGXW_G17_JOB_PHASE_DRAW = 2, /* both records published */
    /* 0.19.20.0: a compute (inflight_generation is then the compute generation). */
    AGXW_G17_JOB_PHASE_COMPUTE_INSTALL = 3, /* queue 12's install record published */
    AGXW_G17_JOB_PHASE_COMPUTE = 4          /* a dispatch record published */
};
/* live_boot.rs budgets, from the phase's doorbell (the counter at the boot's
 * admitted rate; 1 ms per service call when the platform has none). */
#define AGXW_G17_JOB_COMPUTE_INSTALL_MS AGXW_G17_COMPUTE_INSTALL_BUDGET_MS
#define AGXW_G17_JOB_COMPUTE_DISPATCH_MS AGXW_G17_COMPUTE_DISPATCH_BUDGET_MS

/* agxw_g17_job_service results (negative = agxw_g17_job_result failure). */
enum agxw_g17_job_service_result {
    AGXW_G17_JOB_SERVICE_IDLE = 0,    /* nothing in flight */
    AGXW_G17_JOB_SERVICE_PENDING = 1, /* still running */
    AGXW_G17_JOB_SERVICE_RETIRED = 2  /* the in-flight generation retired; *tag set */
};

/* 0.19.21.0 (FAILURE-MODES-g17-compute.md F118): render generation
 * `generation`'s record while it is in the ring (slot (generation - 1) % 64
 * still holds it), else NULL (0, not yet begun, or overwritten 64 later).
 * Reads only. */
const struct agxw_g17_job_generation *agxw_g17_job_generation_record(const struct agxw_g17_job *job,
                                                                     uint32_t generation);

/* Linux J813 known answers (spec 5.1). */
extern const uint8_t agxw_g17_triangle_bundle_sha256[32];
extern const uint8_t agxw_g17_triangle_rgba_sha256[32];

void agxw_g17_sha256(const uint8_t *data, size_t size, uint8_t out[32]);

/* Repeat the triangle as the next generation on the running session, after
 * the previous generation completed (Linux prepare_application_frame +
 * rebuild_retired_frame + publish_next_draw + publish_graphics_records).
 * The output pages are refilled with 0xa5 first, so a pass proves this
 * generation drew. Returns AGXW_G17_JOB_OK, a refusal before any write
 * (ERR_STATE / ERR_BUSY: the session continues), or a failure after
 * publication (the session faults, both CPUs stop, everything is kept). */
int agxw_g17_job_run_next(struct agxw_g17_job *job, const struct agxw_g17_job_expect *expect);

/* Items 78-83: a device VM owned by the caller (WDDM). `mapper` is
 * configured over the device's root (42/42), `context` is its TTBAT slot
 * (5..62) and ttb0/ttb1 what its owner publishes there. */
struct agxw_g17_job_vm {
    struct agxw_kernel_uat_mapper *mapper;
    uint32_t context;
    uint64_t ttb0, ttb1;
};

/* Item 86: one ops->allocate request. */
struct agxw_g17_job_request {
    uint32_t purpose; /* enum agxw_g17_job_purpose */
    uint32_t reserved;
    uint64_t bytes;
};
#define AGXW_G17_JOB_PLAN_MAX 240u
/* The first-command geometry the WDDM driver prewarms for: the J813 triangle
 * client's (gpu/g17-triangle-client): 256x256, one layer, 32x32 utiles. */
#define AGXW_G17_JOB_PREWARM_WIDTH 256u
#define AGXW_G17_JOB_PREWARM_HEIGHT 256u
#define AGXW_G17_JOB_PREWARM_LAYERS 1u
#define AGXW_G17_JOB_PREWARM_UTILE 32u

/* Item 86: the exact (purpose, bytes) sequence agxw_g17_job_open asks
 * ops->allocate for, in order, when it opens on a device VM and succeeds.
 * Only the target and TPC sizes depend on the input: the first command's
 * geometry (agxw_g17_render_target_layout); a refusal or failure asks for a
 * prefix of it. Pure. Returns the count, or 0 when the geometry has no
 * target layout or `capacity` is too small. */
uint32_t agxw_g17_job_memory_plan(uint32_t width, uint32_t height, uint16_t layers,
                                  uint8_t utile_width, uint8_t utile_height,
                                  struct agxw_g17_job_request *out, uint32_t capacity);
uint32_t agxw_g17_job_memory_plan_ex(uint32_t width, uint32_t height, uint16_t layers,
                                     uint8_t utile_width, uint8_t utile_height,
                                     uint32_t pb_blocks,
                                     struct agxw_g17_job_request *out, uint32_t capacity);

/* Item 87: blocks made ahead of agxw_g17_job_open, one slot per plan entry.
 * Single-threaded: the caller serializes every call (the WDDM driver holds a
 * spin lock around each one, never across the allocation itself). Memory is
 * handed out at most once and never returned. */
enum agxw_g17_job_pool_state {
    AGXW_G17_POOL_EMPTY = 0,
    AGXW_G17_POOL_FILLING = 1, /* claimed: its backing is being allocated */
    AGXW_G17_POOL_READY = 2,
    AGXW_G17_POOL_TAKEN = 3    /* handed out; claimable again for a refill */
};
struct agxw_g17_job_pool {
    uint32_t count; /* plan entries */
    uint32_t ready;
    uint32_t hits;
    uint32_t misses;
    struct agxw_g17_job_request plan[AGXW_G17_JOB_PLAN_MAX];
    uint32_t state[AGXW_G17_JOB_PLAN_MAX];
    struct agxw_g17_job_memory memory[AGXW_G17_JOB_PLAN_MAX];
};
/* Empty slots for agxw_g17_job_memory_plan of this geometry. Returns the
 * slot count, 0 on a refused geometry (then every take misses). */
uint32_t agxw_g17_job_pool_init(struct agxw_g17_job_pool *pool, uint32_t width, uint32_t height,
                                uint16_t layers, uint8_t utile_width, uint8_t utile_height);
uint32_t agxw_g17_job_pool_init_ex(struct agxw_g17_job_pool *pool, uint32_t width, uint32_t height,
                                   uint16_t layers, uint8_t utile_width, uint8_t utile_height,
                                   uint32_t pb_blocks);
/* 1 and the slot's request when slot `index` needs backing (empty, or its
 * block was taken): the slot is then FILLING until agxw_g17_job_pool_publish.
 * 0 when there is nothing to do. */
int agxw_g17_job_pool_claim(struct agxw_g17_job_pool *pool, uint32_t index,
                            struct agxw_g17_job_request *request);
/* End a claim. `memory` (exactly the requested bytes, zeroed) makes the slot
 * READY; NULL or a mismatch leaves it EMPTY (it is not taken back). */
void agxw_g17_job_pool_publish(struct agxw_g17_job_pool *pool, uint32_t index,
                               const struct agxw_g17_job_memory *memory);
/* 0 and a READY block of exactly (purpose, bytes), now TAKEN (a hit);
 * otherwise -1 (a miss) and `out` is untouched. Never waits. */
int agxw_g17_job_pool_take(struct agxw_g17_job_pool *pool, uint32_t purpose, uint64_t bytes,
                           struct agxw_g17_job_memory *out);

/* Open a session on `vm`, whose client pages are already mapped: translate
 * `first` against them (it sizes the target memory), build the driver
 * objects in the private range, the job graph and the queues, and install
 * them. Generation 1 is then agxw_g17_job_submit. Refusals before anything
 * is allocated or published keep the session; a failure after that faults. */
int agxw_g17_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                      const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                      const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes);
int agxw_g17_job_open_ex(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                         const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                         const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes,
                         const struct agxw_g17_render_resource_plan *render_plan);

/* Item 90 (render-start FAILURE-MODEL.md A11, boot 98): one job graph per
 * boot. Its kernel VAs (graph, signals, queues, job list, SKSM rings and
 * their lower aliases), queues 10/11 and PB/UMA descriptor slots are fixed
 * and stay with the firmware until reboot. A second agxw_g17_job_open while
 * they are taken is refused (ERR_BUSY, stage JOB_GRAPH, detail
 * AGXW_G17_JOB_GRAPH_OWNED | the claimed contexts >> 5) before anything is
 * allocated; a later device takes the retired session over instead
 * (Linux resources.rs hand_off_application, graphics_job.rs rebind_vm). */
#define AGXW_G17_JOB_GRAPH_OWNED UINT64_C(0x900000)
/* 1 when a device-VM session can be handed to another VM now: published,
 * its last generation retired with every retirement condition, nothing in
 * flight, not faulted, the boot running. Reads shared words only. */
int agxw_g17_job_handoff_ready(struct agxw_g17_job *job);
/* Genuine all-queue/stamp/outer-head retirement, without the next-generation
 * handoff admission limit. Does not synthesize display/VSync retirement. */
int agxw_g17_job_retirement_proven(struct agxw_g17_job *job);
/* Per-generation retirement proof: full owner_retired when the pipeline is
 * idle (inflight_count == 0), or per-slot scheduler + progress stamps +
 * signalled proof when generation retired ahead of newer pipelined work. */
int agxw_g17_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
int agxw_g17_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
/* Wave 5 (Option 2A): 1 iff `command` is a paired same-VM render matching
 * job->parameters (width, height, layers, utile_config) that can be published
 * onto the live hardware ring behind an in-flight render generation. */
int agxw_g17_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes);
/* Depth-8 same-VM on-chip compute pipelining: 1 iff Queue 12 is installed,
 * currently running compute work on this VM, and has a free pipeline slot. */
int agxw_g17_job_can_pipeline_compute(const struct agxw_g17_job *job);
int agxw_g17_job_can_pipeline_compute_cmd(const struct agxw_g17_job *job, const void *payload,
                                          size_t bytes);
/* 1 when the oldest in-flight paired draw has visible per-slot fragment
 * completion (STAMPS_A/B == gen * 0x100 or scheduler completed == 2) while
 * JOB_LIST / outer / inner are still settling. */
int agxw_g17_job_needs_settle(const struct agxw_g17_job *job);
int agxw_g17_job_tail_needs_settle(const struct agxw_g17_job *job);
/* Read hardware TA (+0x00/+0x08) and Fragment (+0x10/+0x18) timestamps for
 * `generation`'s pipeline slot. Returns 1 on success, 0 if unavailable. */
int agxw_g17_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                 uint64_t *ta_start, uint64_t *ta_end,
                                 uint64_t *frag_start, uint64_t *frag_end);
/* Read hardware start/end timestamps for compute `generation`'s pipeline slot. */
int agxw_g17_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                         uint64_t *start_out, uint64_t *end_out);
/* Hand the retired session to `vm`: same context (the queues, channel
 * configs and descriptors name it), so vm->context must be the job's and
 * its owner publishes TTBAT[context] = (vm->ttb0, vm->ttb1) itself. Every
 * driver object is aliased into `vm` at its own VA, backing and protection
 * (with its guard pages left unmapped): the firmware sees the same job, only
 * TTBAT[context]'s root changed. Nothing firmware-visible is written, freed
 * or remapped. Refusals: ERR_ARGUMENT (another context, a bad mapper or
 * ttb), ERR_STATE (not handoff-ready, or, while agxw_g17_job_scrub_enforced,
 * not scrubbed since the job was last aliased into a VM: detail
 * AGXW_G17_JOB_NOT_SCRUBBED | scrubs), ERR_MAPPING
 * (the VM already maps a page or guard page an object needs: nothing mapped;
 * or a mapping failed: what was mapped stays, the caller breaks that VM).
 * job->handoff_detail says where. A rebind that maps anything consumes the
 * scrub. On success the next generation must carry a command (submit with
 * NULL is ERR_STATE) and submit checks TTBAT[context] names the new VM. */
#define AGXW_G17_JOB_NOT_SCRUBBED UINT64_C(0x910000)
int agxw_g17_job_rebind(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm);
/* Item 50 (per-submit multi-process hand-off): native TLBI ASIDE1OS retracts
 * the outgoing VM's translations before the incoming VM is published, so one
 * shared job moves from VM to VM per submit without scrubbing firmware-advanced
 * USC/PB pool counters (H6) and without unmapping/remapping already-aliased
 * identical pool pages when returning to a previous VM (H4/H5). */
#define AGXW_G17_JOB_REBIND_NO_SCRUB      0x1u
#define AGXW_G17_JOB_REBIND_ALLOW_ALIASED 0x2u
int agxw_g17_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                           uint32_t flags);
int agxw_g17_job_handoff(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm);
/* Fast hand-off for a VM whose aliased driver objects and guard pages are
 * already mapped, adopted, and verified intact with no intervening UAT changes. */
int agxw_g17_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm);

/* Items 91, 92 (render-start A12, A13): before another VM can see the retired
 * session, return its allocators and driver objects to exactly what a first
 * agxw_g17_job_open builds, by the open's own encoders. Every driver object
 * mapped into a client VM is zeroed; the USC directory and free list, PB page
 * list and deflake page are encoded again; in the graph the previous
 * command's descriptors are zeroed and the PB manager records, scene 1, USC
 * owner, statistics and timestamps go back to the open's; PB slot 0 and UMA
 * slot 1 are rewritten with both rings at their start (item 92: 0.19.13.0
 * reset the lists but kept these counters, and boot 101's second device drew
 * a wrong image at its sixth generation). The scheduler, signals, queues,
 * job list and rings are left as they are (classification in agxw_agx3_job.c).
 * Ends with the platform barrier. Needs a handoff-ready job whose VM is no
 * longer published: ERR_STATE otherwise, nothing written, job->scrub_detail =
 * inflight << 32 | generation, AGXW_G17_JOB_SCRUB_PUBLISHED | context, or the
 * VA of an object that is not intact. Sets job->scrubbed, job->scrub_bytes
 * (46,088,192 for the 256x256 geometry) and job->scrubs. Bounded memset of
 * that many write-combined bytes: call it at PASSIVE outside any submit path
 * (the WDDM driver does it in DestroyDevice). */
#define AGXW_G17_JOB_SCRUB_PUBLISHED UINT64_C(0x5c2b00)
int agxw_g17_job_scrub(struct agxw_g17_job *job);
/* 1 when agxw_g17_job_rebind requires the scrub for `job` (every build
 * without AGXW_G17_BRINGUP_UNSAFE_HANDOFF, and a bring-up build without
 * AGXW_G17_JOB_UNSAFE_NO_SCRUB); 0 in the bring-up opt-out. */
int agxw_g17_job_scrub_enforced(const struct agxw_g17_job *job);

/* Items 71-77, the WDDM path. Publish the next generation and return
 * without waiting: `command` (NULL repeats the previous one) is translated
 * and may rebuild target state after all installed queues retire; with the
 * split on only the TA record goes out. `expect` (NULL in WDDM) refills the output with 0xa5
 * and has service read it back at retirement. Refusals write nothing
 * (ERR_STATE, ERR_BUSY, ERR_TRANSLATE: the session continues); a failure
 * after the first write faults the session. */
int agxw_g17_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                        uint64_t tag, const struct agxw_g17_job_expect *expect);
int agxw_g17_job_submit_ex(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                           const struct agxw_g17_render_resource_plan *render_plan, uint64_t tag,
                           const struct agxw_g17_job_expect *expect);
int agxw_g17_job_flush_doorbell(struct agxw_g17_job *job);
void agxw_g17_job_set_barriers(struct agxw_g17_job *job, uint16_t vdm_barrier, uint16_t cdm_barrier);
/* Translate a command; compare = 1 additionally diagnoses differences from
 * job->parameters for the historical fixed-shape refusal replay. Production
 * submit uses compare = 0 plus the owned target-rebuild admission,
 * with the client VM's covers() supplied by the caller (NULL: the job's own
 * VM walk). For the refusal replay (integration/agx-wddm-g17-refusal), on a
 * zeroed job whose parameters hold the retained values. Writes job->next_*,
 * job->trace (as the check does) and *refusal; returns 0 or ERR_TRANSLATE. */
int agxw_g17_job_check_command(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                               int compare,
                               int (*vm_covers)(void *context, uint64_t va, uint64_t size, int write),
                               void *vm_context, struct agxw_g17_job_refusal *refusal);
/* 0.19.20.0 (FAILURE-MODES-g17-compute.md N2, N3): the compute check alone,
 * as agxw_g17_job_submit_compute runs it first: agxw_g17_translate_compute
 * (parse, prior, admission, translate) against the job's VM through
 * translate_covers, then the stream words. Reads the VM and the stream only;
 * fills job->refusal (cleared first) and, on success, job->compute_command.
 * The miniport runs it at SubmitCommandVirtual, before the submit queues.
 * Returns 0, ERR_UNSUPPORTED, ERR_TRANSLATE, or ERR_STATE (no live job). */
int agxw_g17_job_check_compute(struct agxw_g17_job *job, const void *payload, size_t bytes);
/* Item 50: same check against a specific incoming VM's mapper (for example when
 * another VM currently owns the shared job in flight). Reads only; does not
 * mutate job->vm or job->compute_command when mapper != job->vm. */
int agxw_g17_job_check_compute_vm(struct agxw_g17_job *job,
                                  struct agxw_kernel_uat_mapper *mapper,
                                  const void *payload, size_t bytes);
/* Pre-queue render admission check against an incoming VM's mapper (mirrors
 * agxw_g17_job_check_compute_vm so refused renders fail synchronously at
 * SubmitCommandVirtual rather than poisoning the shared job when drained). */
int agxw_g17_job_check_render_vm(struct agxw_g17_job *job,
                                 struct agxw_kernel_uat_mapper *mapper,
                                 const void *payload, size_t bytes);
/* The compute evidence's common fields (job may be NULL: compute before any
 * render job): status, translate_status, job_check, step, the payload's
 * command[0..2] and retained[0..3] (see AGXW_G17_JOB_CHECK_COMPUTE). The
 * covers() fields and command[3..4] are left to the caller. Pure. */
void agxw_g17_job_compute_evidence(const struct agxw_g17_job *job, const void *payload,
                                   size_t bytes, uint32_t step, int32_t result, int32_t status,
                                   struct agxw_g17_job_refusal *out);
/* 0.19.20.0: publish one compute (one drm_asahi_cmd_compute payload) on the
 * retained job, after a retired render, and return without waiting;
 * agxw_g17_job_service retires it (*tag) or faults. The first one builds
 * queue 12 (five objects mapped once, the install record); service then
 * publishes generation 1's dispatch when the install retired. Refusals write
 * nothing firmware-visible: ERR_STATE (no live job, something in flight, the
 * VM not published), the check's (job->refusal filled), ERR_BUSY (the last
 * render or queue 12 not retired, queue 12 owned by someone else),
 * ERR_UNSUPPORTED (the session gate), ERR_ALLOCATION (queue-12 memory: what
 * was allocated is kept for the next attempt). Any failure from the first
 * queue-12 mapping or write on faults the session (device lost). */
int agxw_g17_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                uint64_t tag);
int agxw_g17_job_submit_compute_ex(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                   const struct agxw_g17_compute_resource_plan *resource_plan,
                                   uint64_t tag);
/* J715 (G16G): the asahi attachment lists (24-byte drm_asahi_attachment records, at most 16
 * each) of the next submit or submit_compute only. The G16G backend hands them to the agx16
 * encoders; every other backend ignores them (0). */
int agxw_g17_job_set_attachments(struct agxw_g17_job *job, const void *vertex, uint32_t vertex_count,
                                 const void *fragment, uint32_t fragment_count,
                                 const void *compute, uint32_t compute_count);
/* One bounded step for the generation in flight: services the firmware,
 * publishes a split generation's fragment record once its TA retired, and
 * reports retirement (*tag) or a failure (faulted, terminal). A compute: the
 * install (1 s) then the dispatch (10 s), each from its doorbell; a timeout
 * or a firmware error faults (device lost). AGXW_G17_JOB_ERR_HALTED does not:
 * a generation that finished before the halt still retires first. */
int agxw_g17_job_service(struct agxw_g17_job *job, uint64_t *tag);
/* The firmware stopped the GPU (AGXW_G17_JOB_ERR_HALTED, or a halt seen with
 * nothing in flight): lets it reset the GPU and ends everything in flight. The
 * session goes on with the next generation. May sleep.
 *   0                       reset; nothing is in flight any more
 *   AGXW_G17_JOB_ERR_BUSY   the GPU is not halted, or this firmware has no such
 *                           handshake: nothing touched
 *   other                   not recovered: agxw_g17_job_fail_stop() */
int agxw_g17_job_recover(struct agxw_g17_job *job);
/* Gives the session up: faults it, ends what is in flight with `status`. */
void agxw_g17_job_fail_stop(struct agxw_g17_job *job, int status);
/* Lockless read-only split-TA readiness peek for completion-thread fast polling:
 * inspects only immutable job/boot rings (outer pointers and TA end timestamp). */
int agxw_g17_job_ta_split_ready_at(const struct agxw_g17_job *job, uint32_t expected_outer_head);
/* Item 88 (render-start FAILURE-MODEL.md A9): how far the generation in
 * flight (else the last retired one) got, from the shared words service
 * reads anyway: no firmware call, no write to firmware-visible memory. With
 * `snapshot_trace` the trace's FINAL snapshot and completion words are
 * refreshed too, so a persisted trace shows the stall (retirement or a
 * fault overwrites them again). All zero for NULL or an unpublished job. */
void agxw_g17_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                 struct agxw_g17_stall_progress *out);

/* `job` must be zero-initialized by the caller and outlive the session.
 * Requires boot->running (not faulted, not crashed). `gfx_data_view` is a
 * read-only, uncached CPU view of the GFX firmware DATA region (0x134000
 * bytes); it is only read. Returns 0 only when the job retired (outer
 * [4,4,4], inner [[4,4,4],[4,4,4]], pair complete with 0xc00) and the
 * read-back pixels in job->rgba pass the oracle and hash to
 * expect->output_sha256. Returns an agxw_g17_job_result otherwise; after
 * publication the session is faulted. Nothing is ever freed. */
/* Cold compute never fabricates a graphics generation. */
int agxw_g17_job_open_compute(struct agxw_g17_job *, struct agxw_g17_boot *,
                               const struct agxw_g17_job_ops *, const uint8_t *,
                               const struct agxw_g17_job_vm *, const void *, size_t);
/* First graphics use installs the graphics owner. Later calls prepare an
 * admitted size change only after all-queue retirement; no draw is published.
 * The KMD must refresh its census when retired_target_count changes, before
 * submit. Partial allocation/mapping errors fault and retain the whole job. */
int agxw_g17_job_prepare_graphics(struct agxw_g17_job *, const void *, size_t);
int agxw_g17_job_prepare_graphics_ex(struct agxw_g17_job *, const void *, size_t,
                                     const struct agxw_g17_render_resource_plan *);
/* Complete census or zero; never a truncated/partially valid list. */
uint32_t agxw_g17_job_collect_objects(struct agxw_g17_job *,
                                     const struct agxw_g17_job_object **, uint32_t);

int agxw_g17_job_run_triangle(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                              const struct agxw_g17_bundle *bundle,
                              const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                              const struct agxw_g17_job_expect *expect);

#if defined(__cplusplus)
}
#endif
#endif
