/* SPDX-License-Identifier: MIT */
/*
 * J813 G17 render-only adapter (AGXW_START_MODE_G17_RENDER, checkpoint 2b/2c):
 * the glue between dxgkrnl's GpuMmu paths and the WDK-free G17 cores.
 *
 *   CreateDevice    -> AgxwG17rVmCreate: a TTBAT slot 5..62 for the VM, never
 *                      one a retained job session still owns; a per-VM empty
 *                      upper root (ttb1).
 *   SetRootPageTable-> AgxwG17RenderSetRootLocked: TTBAT[ctx] = (VidMm's root
 *                      twin, empty root) through the boot session's handoff
 *                      lock (publish, or replace for a slot this VM owns).
 *   SubmitCommand-  -> AgxwG17RenderSubmitLocked: one drm_asahi RENDER or
 *   Virtual            COMPUTE command per DMA buffer; the VM's first render
 *                      opens a job session over a 42/42 mapper configured on
 *                      that root, then every render is agxw_g17_job_submit and
 *                      every compute agxw_g17_job_submit_compute (tag = fence),
 *                      one generation in flight per job, in fence order. A
 *                      compute is checked before it queues and refused before
 *                      the VM has a render job (FAILURE-MODES-g17-compute.md N).
 *   2 ms poll       -> AgxwG17RenderService: agxw_g17_job_service per VM in
 *                      flight; fences are reported in submission order, with
 *                      no driver lock held, through AgxwCompletionNotifyScheduler.
 *                      The oldest unreported fence is timed (A9): SERVICE /
 *                      STALL at 700 ms and 1500 ms, written before a TDR.
 *   any failure     -> terminal: the session is faulted (firmware stopped,
 *                      everything retained), the fence is reported as a page
 *                      fault and every later submit is refused (adapter lost).
 *
 * Nothing allocated here is ever freed: roots, mappers, tables, jobs and
 * shadow leases may be reachable from TTBAT or a firmware queue until reboot.
 * Every refusal and failure is journaled (AgxwDdiJournal in the driver key,
 * integration/agx-wddm-g17-render-start/decode-ddi-journal.py).
 *
 * Locking: every VM/job/fence-ring mutation runs under Adapter->DeviceLock
 * (CreateDevice, DestroyDevice, SetRootPageTable, BuildPagingBuffer and
 * SubmitCommandVirtual already hold it; the service takes it). The journal has
 * its own spin lock. Scheduler notifications are sent with no lock held:
 * dxgkrnl may call ResetFromTimeout synchronously from DxgkCbNotifyInterrupt.
 */
#include "AppleAgxWddm.h"
#include "agxw_agx3_boot.h"
#include "agxw_agx3_job.h"
#include "agxw_agx3_refusal.h"
#include "agxw_agx3_translate.h"

#define AGXW_G17R_TAG 'R71G'
#define AGXW_G17R_MAGIC 0x52373147u /* 'G17R' */
#define AGXW_G17R_PAGE 0x4000u
#define AGXW_G17R_MAX_COMMANDS 16u
#define AGXW_G17R_PENDING 64u
#define AGXW_G17R_PENDING_GLOBAL 256u
#define AGXW_G17R_HANDOFF_JOURNAL 16
#define AGXW_G17R_PAYLOAD_MAX 1024u
#define AGXW_G17R_TABLES 4096u
/* Slots 1..63 are live device VMs (indexed by VmId); 64..127 hold the jobs of
 * destroyed devices, still serviced by the poll until reboot (fix 2). */
#define AGXW_G17R_RETAINED 64u
#define AGXW_G17R_SLOTS (AGXW_VM_CONTEXT_COUNT + AGXW_G17R_RETAINED)
/* Driver objects per job (agxw_agx3_job.h user objects) and the largest one. */
#define AGXW_G17R_OBJECTS AGXW_G17_JOB_MAX_USER_OBJECTS
#define AGXW_G17R_OBJECT_PAGES 256u
/* DestroyDevice waits this long, servicing, for a VM's work to go idle (fix 3). */
#define AGXW_G17R_DESTROY_WAIT_MS 5000u
/* Boot 2 (FAILURE-MODES-boot2-fence.md L6): KeBugCheckEx(VIDEO_TDR_FAILURE)'s
 * P2 when a lost session's GPU off cannot be confirmed; P3 the step, P4 the
 * last values read (AgxwG17SessionGpuOffLocked). The halt's tags, the high
 * half of the boot fault's detail (the low half: the loss's result). */
#define AGXW_G17R_HALT_BUGCHECK 0x47313748u /* 'G17H' */
/* T3: P2 when a reset nested above PASSIVE finds a GPU that may still run;
 * P3 the IRQL. */
#define AGXW_G17R_HALT_TDR_BUGCHECK 0x47313754u /* 'G17T' */
#define AGXW_G17R_HALT_LOSE 0x4c4f5345u     /* 'LOSE' */
#define AGXW_G17R_HALT_DROP 0x44524f50u     /* 'DROP' */
/* Boot 2, M3's call (a): the walked processes kept (W4: past it, all). */
#define AGXW_G17R_WALKED_PROCESSES 64u
/* Expected-and-benign VidMm writes into the driver range journaled per boot. */
#define AGXW_G17R_SKIP_JOURNAL 8
#define AGXW_G17R_WHERE(vm, ctx, cid) \
    ((ULONG)((vm) & 0xffu) | ((ULONG)((ctx) & 0xffu) << 8) | ((ULONG)((cid) & 0xffffu) << 16))
/* Must equal prot_user_rw in core/agxw_agx3_job.c: every driver object of a
 * device VM is mapped through user_object() with that protection. */
static const struct ntasi_agx_uat_prot AgxwG17rObjectProt = {1, 2, 1, 0, 2, 0, 1};

/* J715 (G16G): the asahi attachment lists in force for one command (SET_*_ATTACHMENTS),
 * carried with it to its publication: vertex then fragment for a render, compute for a
 * compute; at most 16 per stage (GET_PARAMS max_attachments). */
#define AGXW_G17R_ATTACH_MAX 16u
typedef struct _AGXW_G17R_CMD_ATTACH {
    uint8_t Vertex, Fragment, Compute;
    struct ntasi_kmd_uapi_attachment List[2u * AGXW_G17R_ATTACH_MAX];
} AGXW_G17R_CMD_ATTACH;

typedef struct _AGXW_G17R_PENDING_SUBMIT {
    ULONG Slot; /* Item 50: submitting VM slot (global FIFO pending queue) */
    UINT Fence;
    uint32_t Bytes;
    BOOLEAN FinalInSubmit;
    AGXW_PRIMARY_WRITE_SET *PrimaryWrites;
    /* Non-owning pointer on command 0 of a queued multi-command submit that
     * targets a Standard Primary: drained at idle to validate & copy CPU->Native
     * once before command 0 runs (owned & retired by the FinalInSubmit entry). */
    AGXW_PRIMARY_WRITE_SET *PrepPrimaryWrites;
    /* 0.19.18.0: the header and context, so a refusal at publication keeps
     * the bytes the KMD received (FAILURE-MODES-refusal-evidence.md C6).
     * 0.19.20.0: Header.cmd_type routes the publication to render or compute
     * (FAILURE-MODES-g17-compute.md F73). */
    struct ntasi_kmd_uapi_cmd_header Header;
    ULONG ContextId;
    struct agxw_g17_compute_resource_plan ComputeResourcePlan;
    struct agxw_g17_render_resource_plan RenderResourcePlan;
    AGXW_G17R_CMD_ATTACH Attach; /* J715 */
    uint8_t Payload[AGXW_G17R_PAYLOAD_MAX];
} AGXW_G17R_PENDING_SUBMIT;

typedef struct _AGXW_G17R_PARSED_CMD {
    struct ntasi_kmd_uapi_cmd_header Header;
    const uint8_t *Payload;
    BOOLEAN Compute;
    struct agxw_g17_compute_resource_plan ComputeResourcePlan;
    struct agxw_g17_render_resource_plan RenderResourcePlan;
    AGXW_G17R_CMD_ATTACH Attach; /* J715 */
} AGXW_G17R_PARSED_CMD;

/* C1: every command that reaches a job (header.size <= AGXW_G17R_PAYLOAD_MAX,
 * refused at CMD_HEADER otherwise) fits the persisted record whole. */
_Static_assert(sizeof(struct ntasi_kmd_uapi_cmd_header) == AGXW_G17_REFUSAL_HEADER_BYTES,
               "cmd_header");
_Static_assert(AGXW_G17_REFUSAL_HEADER_BYTES + AGXW_G17R_PAYLOAD_MAX <= AGXW_G17_REFUSAL_BYTES,
               "a command that reaches a job fits the refusal record");

/* Stage E: the layouts agxw_unified_np_classify (core/agxw_unified_noprod.c)
 * reads as bytes, tied to the real structs. */
_Static_assert(sizeof(struct ntasi_kmd_uapi_cmd_header) == 8u &&
                   offsetof(struct ntasi_kmd_uapi_cmd_header, cmd_type) == 0u,
               "agxw_unified_np_classify reads cmd_type as the first u16 of 8 bytes");
_Static_assert(NTASI_KMD_UAPI_CMD_RENDER == 0 && NTASI_KMD_UAPI_CMD_COMPUTE == 1,
               "agxw_unified_np_classify command types");
_Static_assert(AGXW_SUBMIT_PRIVATE_VERSION_V6 == 6u &&
                   sizeof(struct agxw_submit_private_v6) == 32u &&
                   offsetof(struct agxw_submit_private_v6, primary_write_range_count) == 28u,
               "agxw_unified_np_classify v6 write declaration layout");

typedef struct _AGXW_G17R_INFLIGHT_SLOT {
    UINT Fence;
    uint32_t Generation;
    BOOLEAN Compute;
    BOOLEAN FinalInSubmit;
    BOOLEAN SplitTaRecorded;
    LONGLONG SubmitQpc;
    LONGLONG FragQpc;
    AGXW_PRIMARY_WRITE_SET *PrimaryWrites;
} AGXW_G17R_INFLIGHT_SLOT;

typedef struct _AGXW_G17R_VM {
    uint32_t Context; /* TTBAT slot 5..62, 0 = none */
    BOOLEAN Assigned;
    BOOLEAN Published;
    BOOLEAN Stale;      /* root replaced under a live job session */
    BOOLEAN JobBroken;  /* open failed or the driver mappings could not be restored */
    BOOLEAN Inflight;
    BOOLEAN Retained;   /* a destroyed device's job (slot >= AGXW_VM_CONTEXT_COUNT) */
    BOOLEAN Redirected; /* TTBAT names the empty root: VidMm's root may be freed */
    /* A11: this device took a retained job over at CreateDevice (with its
     * TTBAT slot); the job is rebound to this VM at the first submit. */
    BOOLEAN HandOff;
    BOOLEAN PoolsAliased; /* Item 50: driver pools have been aliased into this VM */
    BOOLEAN ObjectsVerified; /* All driver objects + guards verified intact since last UAT change */
    uint32_t VerifiedObjectCount;
    LONGLONG InflightSubmitQpc;
    LONGLONG InflightFragQpc;
    ULONG HandOffFrom; /* the retained record it came from, reused at destroy */
    /* A12: this device's ordinal among those that bound the boot's job (1 =
     * the one that opened it) and the job's generation when it bound; 0 / 0
     * until it opens the job or takes it over. */
    ULONG Ordinal;
    uint32_t FirstGeneration;
    UINT InflightFence;
    AGXW_G17R_INFLIGHT_SLOT InflightSlots[AGXW_G17_JOB_MAX_INFLIGHT];
    uint32_t InflightHead;
    uint32_t InflightTail;
    uint32_t InflightCount;
    HANDLE Process;     /* the device's KMD process (VidMm root owner) */
    uint64_t EmptyRoot;
    PUCHAR EmptyRootCpu;
    uint64_t Root;
    uint64_t Ttb[2];
    struct agxw_kernel_uat_mapper *Mapper;
    struct agxw_g17_job *Job;
    /* Fix 1c/1d: every driver object the job mapped, and check scratch. */
    struct agxw_g17_vm_object *Objects;
    uint32_t ObjectCount;
    uint64_t *CheckPages;
    struct ntasi_agx_uat_path_snapshot *CheckJournal;
    AGXW_G17R_PENDING_SUBMIT *Pending; /* AGXW_G17R_PENDING slots, allocated with the job */
    uint32_t PendingHead;
    uint32_t PendingCount;
    uint32_t Submits;
    uint32_t Retired;
    /* A9: the fence of the journaled JOB_SUBMIT entry (the job's first), and
     * whether the first service pass after it was journaled. */
    UINT JournaledFence;
    BOOLEAN FirstPassJournaled;
    /* 0.51.0.0: per-VM PTE-change vs TLB-flush sequence numbers (DeviceLock). */
    ULONGLONG LastPteChangeSeq;
    ULONGLONG LastTlbFlushSeq;
    /* Snapshot of root/mid PDEs covering [AGXW_J813_DRIVER_START, END) when
     * ObjectsVerified was proven TRUE, so client-surface L1/L2 PDE updates
     * outside the driver VA subtree verify in O(1) without walking 5k+ leaves. */
    BOOLEAN DriverPdeSnapValid;
    uint32_t DriverMidCount;
    uint64_t DriverRootPa;
    uint64_t DriverRootPde;
    uint16_t DriverMidIdx[64];
    uint64_t DriverMidPde[64];
} AGXW_G17R_VM;

#define AGXW_G17R_TABLE_HASH_SIZE 8192u
#define AGXW_G17R_TABLE_HASH_MASK (AGXW_G17R_TABLE_HASH_SIZE - 1u)

typedef struct _AGXW_G17R_TABLE {
    uint64_t Physical;
    PUCHAR Cpu;
    HANDLE OwnerProcess;
    BOOLEAN Free;
    BOOLEAN Reachable;
} AGXW_G17R_TABLE;

#define AGXW_G17R_UMA_BUCKETS 4096u
#define AGXW_G17R_UMA_TAG 'uG7A'
#define AGXW_G17R_UMA_ALLOC_BYTES (AGXW_G17R_PAGE * 2u)

typedef struct _AGXW_G17_UMA_SLAB {
    struct _AGXW_G17_UMA_SLAB *CpuNext;
    struct _AGXW_G17_UMA_SLAB *SharedNext;
    struct _AGXW_G17_UMA_SLAB *RetireNext;
    PVOID RawBase;
    PVOID AlignedCpu;
    uint64_t Physical;
    uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    LONG RefCount;
    BOOLEAN Shared;
} AGXW_G17_UMA_SLAB;

/* Only metadata for committed edits. No CPU pointers or PTE contents leave
 * this history. The submitter can report only edits for its own process. */
typedef struct _AGXW_LEAF_EDIT {
    ULONG64 OwnerOrdinal;
    uint64_t FirstVa;
    ULONG Count;
    ULONG TwinSlot;
    UCHAR Operation;
    UCHAR Flags;
    UCHAR State; /* 0 invalid, 1 valid, 2 skipped */
} AGXW_LEAF_EDIT;

typedef struct _AGXW_G17R_STATE {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    struct agxw_g17_boot *Boot;
    const uint8_t *GfxData;
    struct agxw_g17_job_ops JobOps;
    /* DeviceLock */
    uint64_t ContextsBusy;     /* assigned to a live VM, or retained */
    uint64_t ContextsRetained; /* kept for a retained job session until reboot */
    AGXW_G17R_VM Vm[AGXW_G17R_SLOTS];
    ULONG NextRetained; /* retained slots used (never reused) */
    struct agxw_vm_g17_fence_ring Fences;
    AGXW_G17R_TABLE *Tables;
    /* Fix 1a: AgxwReserveVa (default 1) -- job open requires the process's
     * DxgkCbReserveGpuVirtualAddressRange of the driver range to have succeeded. */
    BOOLEAN RequireReservation;
    volatile LONG LeafSkipsJournaled;
    AGXW_LEAF_EDIT LeafEdits[2048];
    ULONG64 LeafEditCount;
    ULONG TableCount;
    ULONG TableFreeCount;
    BOOLEAN TableFreeTlbiNeeded;
    /* Append-only open-addressed hash (Physical >> 14) -> TableIndex + 1. */
    USHORT TableHash[AGXW_G17R_TABLE_HASH_SIZE];
    /* interlocked */
    volatile LONG Outstanding;
    volatile LONG64 FenceSnapshot; /* agxw_vm_g17_fence_snapshot, with Outstanding (A8) */
    volatile LONG LastHeldFence;   /* the CPU-completed fence last journaled as HELD */
    volatile LONG Lost;
    volatile LONG TimeoutPending;
    volatile LONG ShadowLive;
    volatile LONG ShadowLeases;
    volatile LONG FlushTlb;
    volatile LONG FirstNotifyJournaled;
    /* 0.45.0.0 Pillar 1: 1 when an inflight job is in a no-IRQ phase (TA split
     * wait or one-time compute queue install); 0 during IRQ-driven DRAW/COMPUTE/idle. */
    volatile LONG FastPollNeeded;
    /* Wave 4: 1 when the fence ring's head is ready-to-notify (RETIRED/FAULTED)
     * or notify_failed, so a VSync mutex collision never strands it on the 50 ms
     * watchdog. */
    volatile LONG HeadNotifyPending;
    /* Idle firmware service: with no generation in flight nothing else drains
     * the mailboxes and report rings (the firmware's periodic reports keep
     * arriving), so the poll keeps running and calls agxw_g17_boot_poll every
     * IdleServiceMs (AgxwIdleServiceMs, default 16; 0 = off). */
    ULONG IdleServiceMs;
    volatile LONG64 LastIdlePoll; /* interlocked; DeviceLock writers */
    ULONG IdlePolls;              /* DeviceLock */
    /* A9 (DeviceLock): follows the fence ring's head, the packet dxgkrnl
     * times; journals SERVICE / STALL at 700 ms and 1500 ms. */
    struct agxw_g17_stall_probe Stall;
    /* journal */
    KSPIN_LOCK JournalLock;
    struct agxw_g17_ddi_journal Journal;
    struct agxw_g17_ddi_journal JournalCopy; /* FlushOwner */
    volatile LONG JournalDirty;  /* anything changed since the last write */
    volatile LONG JournalUrgent; /* a refusal/failure: write and flush now */
    volatile LONG64 JournalLastWrite;
    volatile LONG JournalWorkQueued;
    volatile LONG FlushOwner;
    WORK_QUEUE_ITEM JournalWork;
    /* 0.20.3.0 U2b (JournalLock): the adapter-query (type, status) pairs already journalled, for types below 64.
     * Success and failure are separate pairs; a failed type keeps its last failing status. */
    ULONGLONG QaiSucceeded;
    ULONGLONG QaiFailed;
    LONG QaiFailedStatus[64];
    /* 0.20.3.0 U2c (interlocked): when a failing query last wrote the probe record. */
    volatile LONG64 QaiFailureLastWrite;
    /* job evidence to persist at the next PASSIVE, lock-free flush */
    volatile LONG PersistPending;
    struct agxw_g17_job *PersistJob;
    LONG PersistResult;
    /* 0.19.18.0 (FAILURE-MODES-refusal-evidence.md): the boot's command-check
     * refusals. Ledger and scratch: DeviceLock; the record is written once,
     * then only read by the flush (FlushOwner). */
    struct agxw_g17_refusal_ledger Refusals;
    uint8_t RefusalCommand[AGXW_G17_REFUSAL_HEADER_BYTES + AGXW_G17R_PAYLOAD_MAX];
    volatile LONG RefusalRecordPending; /* Refusals.record to write (flushed) */
    volatile LONG RefusalCountPending;  /* RefusalCountValue to write */
    volatile LONG RefusalCountValue;
    LONG RefusalAttempts;               /* FlushOwner: record writes tried */
    /* L2: AgxwPersistRefusedPayload (driver key) at start: keep the bytes. */
    BOOLEAN PersistRefusedPayload;
    /* 0.19.20.0 (FAILURE-MODES-g17-compute.md F107, DeviceLock): the job whose
     * render generations the TIB lines follow, and the tib its last one
     * encoded (AGXW_G17R_TIB_NONE before its first). */
    const struct agxw_g17_job *TibJob;
    uint32_t LastTib;
    /* First-draw experiment (FAILURE-MODES-first-draw-lift.md, interlocked;
     * written only under the adapter's J813FirstDrawLift): the first lifted
     * submit was journalled; submits refused for their private version. */
    volatile LONG FirstDrawPassMarked;
    volatile LONG FirstDrawVersionRefused;
    /* FAILURE-MODES-user-present-path.md (interlocked): Present calls of
     * non-GDI contexts, present packets the user-present handler took, and
     * present packets the TDR drain gate refused. */
    volatile LONG PresentCalls;
    volatile LONG PresentPackets;
    volatile LONG PresentDrainRefused;
    /* FAILURE-MODES-user-present-path-2.md L4 and Q12 (interlocked): write
     * sets refused for a displayed direct primary; raw table page resolutions. */
    volatile LONG DirectPrimaryBusy;
    volatile LONG RawTablePages;
    /* Part 4 (interlocked): sticky-cause flips dropped under R1. */
    volatile LONG StickyDrops;
    /* Rule B (interlocked): twin-reserve exhaustions. */
    volatile LONG TwinExhaustions;
    /* REFUSALS-FATAL bug 4 (interlocked): SetRootPageTable outcomes charged
     * to one process (AgxwG17RenderNoteSetRootLocked); the flush writes them
     * as driver-key DWORDs of the same names prefixed Agxw. */
    volatile LONG SetRootDesiredEmptyBinds;
    volatile LONG SetRootEntryCountMarks;
    volatile LONG SetRootNotReadyMarks;
    volatile LONG SetRootPublishFailedMarks;
    /* The ruling on bug 4's open point 3 (interlocked): honoured shrinks of a
     * root, and the entries that were valid when forced invalid (summed). */
    volatile LONG SetRootEntryCountHonoured;
    volatile LONG SetRootEntriesValidWhenForced;
    /* Boot 2, M3's call (a) (integration/j813-paging-model/FAILURE-MODES-
     * boot2-fence.md W1-W5; DeviceLock): every process a VM of which had an
     * accepted G17 submit, sticky until reboot. Past the table every process
     * reads walked. */
    HANDLE WalkedProcesses[AGXW_G17R_WALKED_PROCESSES];
    ULONG WalkedProcessCount;
    BOOLEAN WalkedProcessOverflow;
    /* Boot 2, M3's call (c) (W11, W12; DeviceLock): the TTBAT contexts a VM
     * had an accepted G17 submit on. Such a context goes to no other VM until
     * reboot: never picked fresh, never handed off with its retained job.
     * Those whose VM went (counted once each), and the hand-offs refused
     * (interlocked; the flush writes both as driver-key REG_DWORDs). */
    uint64_t ContextsWalked;
    uint64_t ContextsWalkedRetired;
    volatile LONG WalkedSlotsRetired;
    volatile LONG WalkedHandOffsRefused;
    /* Boot 2, item 17 (interlocked): submits AgxwG17RenderBindsDroppedLocked
     * refused (reason 40), counted by the journal writer (its one SUBMIT /
     * BINDS_DROPPED record), written by the flush beside the lift's (45). */
    volatile LONG BindsDroppedRefused;
    /* Boot 2, item 18 (interlocked): the routine churn records seen, by kind
     * (AgxwG17rChurnCount): CREATE_PROCESS's PENDING reservation entry and
     * its OK, CREATE_DEVICE's OK, DESTROY_DEVICE's OK. */
    volatile LONG ChurnCounts[5];
    /* Boot 2, L8 (DeviceLock): a published job's trace was opened or scheduled
     * in this session; the refused opens' traces kept from replacing it. */
    BOOLEAN PublishedJobSeen;
    volatile LONG PersistRefusedKept;
    /* Item 50 (per-submit multi-process hand-off, DeviceLock): one shared
     * TTBAT context slot (slot 5) and one shared render/compute job handed
     * between live client VMs on submit using hardware-proven TLBI ASIDE1OS. */
    /* J715: the SET_*_ATTACHMENTS lists in force while one DMA buffer is parsed
     * (vertex, fragment, compute), DeviceLock held. */
    struct ntasi_kmd_uapi_attachment CurAttach[3][AGXW_G17R_ATTACH_MAX];
    uint8_t CurAttachCount[3];
    uint32_t SharedContext;  /* TTBAT slot 5 (0 in legacy stand-ins) */
    ULONG ActiveSlot;        /* VM slot currently published in hardware TTBAT, 0 = retracted */
    uint64_t ActiveRoot;     /* root PA currently in hardware TTBAT[SharedContext] */
    BOOLEAN TtbatPublished;  /* hardware TTBAT[SharedContext] has been written at least once */
    uint64_t EmptyRoot;      /* shared permanently-zeroed 16 KiB upper/retract root */
    PUCHAR EmptyRootCpu;
    struct agxw_g17_job *SharedJob;
    ULONG SharedJobOwner;    /* VM slot currently bound as SharedJob->vm (0 = parked) */
    ULONG InflightSlot;      /* VM slot with a generation currently in flight (0 = idle) */
    struct agxw_g17_vm_object *SharedObjects;
    uint64_t *SharedCheckPages;
    struct ntasi_agx_uat_path_snapshot *SharedCheckJournal;
    AGXW_G17R_PENDING_SUBMIT *PendingQueue; /* AGXW_G17R_PENDING_GLOBAL FIFO across VMs */
    uint32_t PendingHead;
    uint32_t PendingCount;
    uint32_t SharedObjectCount;
    volatile LONG HandOffSwitches; /* persisted as AgxwHandOffSwitches */
    volatile LONG FaultPid;        /* active/inflight owner PID latched on GPU loss */
    /* Event-driven wake for BuildPagingBuffer walked waits (NotificationEvent). */
    KEVENT WorkRetiredEvent;
    /* Live G17 per-submit performance telemetry (persisted in driver key). */
    ULONG TaInlineMaxUs;     /* AgxwTaInlineUs (default 80 when PendingCount == 0) */
    ULONG TaThreadPollMaxUs; /* AgxwTaPollMaxUs (default 300, max 10000) */
    volatile LONG TaWatchActive;
    volatile LONG TaWatchOuterHead;
    struct agxw_g17_job *volatile TaWatchJob;
    volatile LONG TaPollHits;
    volatile LONG TaPollMisses;
    volatile LONG PendingQueueHits;
    volatile LONG PendingQueuePeak;
    volatile LONG PipelineHits;
    volatile LONG TargetGeomSwitches;
    volatile LONG TargetCacheHits;
    volatile LONG TargetCacheMisses;
    volatile LONG TaInlineHits;
    volatile LONG TaInlineMisses;
    volatile LONG HandoffFastHits;
    volatile LONG ObjectsCheckSkipped;
    volatile LONG ObjectsCheckFull;
    volatile LONG DrawSettleHits;
    volatile LONG64 SubmitRetireCount;
    volatile LONG64 SubmitRetireTotalUs;
    volatile LONG SubmitRetireMaxUs;
    volatile LONG64 PrepCount;
    volatile LONG64 PrepTotalUs;
    volatile LONG64 PrepTargetCount;
    volatile LONG64 PrepTargetTotalUs;
    volatile LONG64 TaCount;
    volatile LONG64 TaTotalUs;
    volatile LONG64 FragCount;
    volatile LONG64 FragTotalUs;
    volatile LONG64 IrqToSvcCount;
    volatile LONG64 IrqToSvcTotalUs;
    volatile LONG64 HwTaCount;
    volatile LONG64 HwTaTotalTicks;
    volatile LONG64 HwFragCount;
    volatile LONG64 HwFragTotalTicks;
    volatile LONG64 HwTaToFragGapCount;
    volatile LONG64 HwTaToFragGapTotalTicks;
    volatile LONG64 HwSpanCount;
    volatile LONG64 HwSpanTotalTicks;
    volatile LONG64 HwComputeCount;
    volatile LONG64 HwComputeTotalTicks;
    volatile LONG64 LastIrqQpc;
    volatile LONG64 FragDbToIrqCount;
    volatile LONG64 FragDbToIrqTotalUs;
    /* 0.48.0.0: host performance effort (25G76 RegionC + 0xe4) & fanless SMC GPU
     * thermal throttling + live Task Manager GPU temperature. */
    ULONG BoostEffort;             /* AgxwEffort (default 0x10000 = 1578 MHz boost) */
    ULONG IdleEffortHoldMs;        /* AgxwIdleEffortMs (default 120 ms normal / 32 ms warm+) */
    volatile LONG64 LastWorkTime;  /* interrupt time of last submit/retire (interlocked) */
    BOOLEAN LastServiceDrainedPending; /* DeviceLock: pass just doorbelled queued submit */
    BOOLEAN DeferredCrossVmDrain;      /* DeviceLock: notify job N before cross-VM handoff */
    volatile LONG64 LastSmcPoll; /* interrupt time of last SMC Tg04/TVD0 read */
    volatile LONG SmcPollPending;
    volatile LONG SmcPollStopping;
    PIO_WORKITEM SmcPollWorkItem;
    HANDLE SmcHandle;            /* cached AppleSmcGpio handle (worker-owned) */
    PFILE_OBJECT SmcFileObj;
    PDEVICE_OBJECT SmcDevObj;
    volatile LONG GpuTempDeciC;  /* tenths of a degree C from SMC GPU/die keys */
    volatile LONG DieTempDeciC;  /* tenths of a degree C from SMC die hotspot */
    volatile LONG SmcFanRpm;     /* max actual RPM across F0Ac/F1Ac */
    volatile LONG SmcMaxFanRpm;  /* max rated RPM across F0Mx/F1Mx */
    volatile LONG SmcPowerDeciW; /* tenths of a Watt from SMC PSTR */
    volatile LONG LostJournalCount; /* cap post-loss DdiJournal spam to preserve pre-TDR ring */
    volatile LONG ThermalLevel;  /* 0=Normal, 1=Warm, 2=Hot, 3=Critical */
    volatile LONG ThermalEffortCap;
    /* 0.51.0.0: monotonic valid-PTE change sequence (DeviceLock). */
    ULONGLONG PteChangeSeqGen;
    /* 0.49.0.0: reclaimable, TLB-safe, refcounted dynamic UMA shadow slabs. */
    AGXW_G17_UMA_SLAB **UmaCpuBuckets;
    AGXW_G17_UMA_SLAB **UmaSharedBuckets;
    AGXW_G17_UMA_SLAB *UmaRetireHead;
    AGXW_G17_UMA_SLAB *UmaFreeHead;
    ULONG UmaFreeCount;
    volatile LONG UmaSlabsLive;
    volatile LONG UmaSlabsPeak;
    volatile LONG UmaSlabsLeased;
    volatile LONG UmaSlabsFreed;
    volatile LONG UmaSharedHits;
    volatile LONG UmaRetirePending;
    /* Heap-resident scratch for AgxwG17rCollectObjects & multi-command submit
     * parsing (serialized by DeviceLock; avoids kernel stack pressure). */
    const struct agxw_g17_job_object *CollectScratch[AGXW_G17R_OBJECTS];
    AGXW_G17R_PARSED_CMD ParsedCmds[AGXW_G17R_MAX_COMMANDS];
} AGXW_G17R_STATE;
#define AGXW_G17R_TIB_NONE 0xffffu

static VOID AgxwG17rVmSyncHead(AGXW_G17R_VM *Vm)
{
    if (Vm->InflightCount == 0u)
    {
        Vm->Inflight = FALSE;
        Vm->InflightFence = 0u;
        Vm->InflightSubmitQpc = 0;
        Vm->InflightFragQpc = 0;
        return;
    }
    {
        const AGXW_G17R_INFLIGHT_SLOT *head = &Vm->InflightSlots[Vm->InflightHead];
        Vm->Inflight = TRUE;
        Vm->InflightFence = head->Fence;
        Vm->InflightSubmitQpc = head->SubmitQpc;
        Vm->InflightFragQpc = head->FragQpc;
    }
}

static VOID AgxwG17rVmPushInflight(AGXW_G17R_VM *Vm, UINT Fence, uint32_t Generation,
                                   BOOLEAN Compute, BOOLEAN FinalInSubmit,
                                   LONGLONG SubmitQpc, LONGLONG FragQpc,
                                   AGXW_PRIMARY_WRITE_SET *PrimaryWrites)
{
    AGXW_G17R_INFLIGHT_SLOT *slot = &Vm->InflightSlots[Vm->InflightTail];
    RtlZeroMemory(slot, sizeof(*slot));
    slot->Fence = Fence;
    slot->Generation = Generation;
    slot->Compute = Compute;
    slot->FinalInSubmit = FinalInSubmit;
    slot->SplitTaRecorded = FALSE;
    slot->SubmitQpc = SubmitQpc;
    slot->FragQpc = FragQpc;
    slot->PrimaryWrites = PrimaryWrites;
    Vm->InflightTail = (Vm->InflightTail + 1u) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u);
    Vm->InflightCount++;
    AgxwG17rVmSyncHead(Vm);
}

static VOID AgxwG17rVmPopInflight(AGXW_G17R_VM *Vm)
{
    if (Vm->InflightCount == 0u)
        return;
    RtlZeroMemory(&Vm->InflightSlots[Vm->InflightHead], sizeof(Vm->InflightSlots[0]));
    Vm->InflightHead = (Vm->InflightHead + 1u) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u);
    Vm->InflightCount--;
    AgxwG17rVmSyncHead(Vm);
}

static BOOLEAN AgxwG17rVmHasPrimaryWrites(const AGXW_G17R_VM *Vm)
{
    for (uint32_t i = 0u; i < AGXW_G17_JOB_MAX_INFLIGHT; i++)
        if (Vm->InflightSlots[i].PrimaryWrites != NULL)
            return TRUE;
    return FALSE;
}

static BOOLEAN AgxwG17rVmHasStandardPrimaryInflight(const AGXW_G17R_VM *Vm)
{
    for (uint32_t i = 0u; i < Vm->InflightCount; i++)
    {
        const uint32_t idx = (Vm->InflightHead + i) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u);
        if (AgxwPrimaryWritesHasStandardPrimary(Vm->InflightSlots[idx].PrimaryWrites))
            return TRUE;
    }
    return FALSE;
}

static uint64_t AgxwG17rReadHwTimestampDelta(const struct agxw_g17_job *Job,
                                             uint32_t Generation,
                                             BOOLEAN Fragment,
                                             uint64_t OverrideEnd)
{
    uint64_t taStart = 0u, taEnd = 0u, fragStart = 0u, fragEnd = 0u;
    uint64_t tsStart, tsEnd;

    if (Job == NULL || Generation == 0u)
        return 0u;
    KeMemoryBarrier();
    if (!agxw_g17_job_read_timestamps(Job, Generation, &taStart, &taEnd, &fragStart, &fragEnd))
        return 0u;
    tsStart = Fragment ? fragStart : taStart;
    tsEnd = OverrideEnd != 0u ? OverrideEnd : (Fragment ? fragEnd : taEnd);
    if (tsStart == 0u || tsEnd <= tsStart || (tsEnd - tsStart) >= UINT64_C(0x100000000))
        return 0u;
    return tsEnd - tsStart;
}

static AGXW_G17R_STATE *AgxwG17rState(PAGXW_ADAPTER Adapter)
{
    PVOID *slot;
    AGXW_G17R_STATE *st;

    if (!AgxwUsesAgx3Backend(Adapter))
        return NULL;
    slot = AgxwG17SessionRenderSlot(Adapter);
    st = slot != NULL ? (AGXW_G17R_STATE *)*slot : NULL;
    return st != NULL && st->Magic == AGXW_G17R_MAGIC ? st : NULL;
}

/* ---- Journal ------------------------------------------------------------------------ */

static VOID AgxwG17rJournalWorker(PVOID Context)
{
    AGXW_G17R_STATE *st = (AGXW_G17R_STATE *)Context;

    if (st == NULL)
        return;
    (VOID)InterlockedExchange(&st->JournalWorkQueued, 0);
    AgxwG17RenderFlushJournal(st->Adapter);
}

static VOID AgxwG17rRequestFlush(AGXW_G17R_STATE *St)
{
    /* Registry writes need PASSIVE_LEVEL; never write while a DDI holds a push
     * lock in a critical region (APCs disabled). Defer to a system worker. */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreApcsDisabled())
    {
        AgxwG17RenderFlushJournal(St->Adapter);
        return;
    }
    if (InterlockedCompareExchange(&St->JournalWorkQueued, 1, 0) == 0)
        ExQueueWorkItem(&St->JournalWork, DelayedWorkQueue);
}

/* Boot 2, item 18 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md
 * J1-J6): the routine record kinds of process and device churn, keyed by
 * DDI, which on boot 178 filled the 64-entry ring with dwm's restart loop.
 * NULL for every other record: failures, refusals and every other reason of
 * these DDIs are rare and always journalled. */
static volatile LONG *AgxwG17rChurnCount(AGXW_G17R_STATE *St, USHORT Ddi, USHORT Reason, LONG Status)
{
    if (Ddi == AGXW_G17_DDI_CREATE_PROCESS && Reason == AGXW_G17_REASON_RESERVATION &&
        Status == STATUS_PENDING)
        return &St->ChurnCounts[0];
    if (Reason != AGXW_G17_REASON_OK)
        return NULL;
    return Ddi == AGXW_G17_DDI_CREATE_PROCESS   ? &St->ChurnCounts[1]
           : Ddi == AGXW_G17_DDI_CREATE_DEVICE  ? &St->ChurnCounts[2]
           : Ddi == AGXW_G17_DDI_DESTROY_DEVICE ? &St->ChurnCounts[3]
           : Ddi == AGXW_G17_DDI_SET_ROOT       ? &St->ChurnCounts[4]
                                                : NULL;
}

static VOID AgxwG17rRecord(AGXW_G17R_STATE *St, USHORT Ddi, USHORT Reason, LONG Status,
                           ULONG Where, ULONGLONG Detail)
{
    volatile LONG *churn;
    KIRQL irql;

    /* Boot 2, item 17: AgxwG17RenderBindsDroppedLocked's refusal is the only
     * SUBMIT / BINDS_DROPPED record; its count survives the ring's wrap. */
    if (Ddi == AGXW_G17_DDI_SUBMIT && Reason == AGXW_G17_REASON_BINDS_DROPPED)
        (VOID)InterlockedIncrement(&St->BindsDroppedRefused);
    /* Boot 2, item 18: a churn kind is journalled for its first 16, then at
     * powers of two; skipped records leave the journal untouched (not dirty,
     * not urgent). The journalled entry carries the kind's running total in
     * where bits 16-31 (saturating), the cid field these DDIs always pass as
     * 0; nothing a caller wrote is lost. */
    /* Preserve pre-loss/pre-TDR ring entries: once the adapter is lost,
     * cap repetitive REASON_LOST entries to the first 4 so DWM submit retries
     * never overwrite the 64-entry ring or hammer ZwFlushKey. */
    if (Reason == AGXW_G17_REASON_LOST)
    {
        if (InterlockedIncrement(&St->LostJournalCount) > 4)
            return;
    }
    churn = AgxwG17rChurnCount(St, Ddi, Reason, Status);
    if (churn != NULL)
    {
        const ULONG count = (ULONG)InterlockedIncrement(churn);

        if (count > 16u && (count & (count - 1u)) != 0u)
            return;
        Where = (Where & 0xffffu) | ((count > 0xffffu ? 0xffffu : count) << 16);
    }
    KeAcquireSpinLock(&St->JournalLock, &irql);
    agxw_g17_ddi_journal_record(&St->Journal, Ddi, Reason, (int32_t)Status, Where, Detail);
    KeReleaseSpinLock(&St->JournalLock, irql);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    {
        /* Only genuine errors, faults, refusals, stalls, timeouts, or drops
         * force an immediate ZwFlushKey disk flush. Routine operational
         * milestones (handoffs, pool prewarm, VA reservations, single-page
         * binds, TIB/present records with NT_SUCCESS) stay on the 1 s
         * background writer so CriticalWorkQueue never stalls in the hive. */
        const BOOLEAN routine_ok =
            Reason == AGXW_G17_REASON_OK ||
            (NT_SUCCESS(Status) &&
             (Reason == AGXW_G17_REASON_REASSERTED ||
              Reason == AGXW_G17_REASON_RESERVATION ||
              Reason == AGXW_G17_REASON_REDIRECTED ||
              Reason == AGXW_G17_REASON_JOB_POOL ||
              Reason == AGXW_G17_REASON_HANDOFF ||
              Reason == AGXW_G17_REASON_SCRUB ||
              Reason == AGXW_G17_REASON_BINDING ||
              Reason == AGXW_G17_REASON_SINGLE_PAGE ||
              Reason == AGXW_G17_REASON_TIB ||
              Reason == AGXW_G17_REASON_PRESENT_PACKET));
        if (!routine_ok)
        {
            (VOID)InterlockedExchange(&St->JournalUrgent, 1);
            AgxwG17rRequestFlush(St);
        }
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderJournal(PAGXW_ADAPTER Adapter, USHORT Ddi, USHORT Reason, LONG Status,
                          ULONG Where, ULONGLONG Detail)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st != NULL)
        AgxwG17rRecord(st, Ddi, Reason, Status, Where, Detail);
}

/* First-draw experiment: TRUE exactly once per session, for the first submit
 * AgxwUnifiedNoProducerRefuse lets through under the lift. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderFirstDrawPassFirst(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL && InterlockedCompareExchange(&st->FirstDrawPassMarked, 1, 0) == 0;
}

/* First-draw experiment: a submit refused for its private version. Every one
 * is counted; only counts 1, 2, 4, 8, ... are journalled (at most 32 entries
 * for any number of refusals), so the ring and its urgent flush are never
 * flooded. where = AGXW_UNIFIED_FD_WHERE_VERSION | Site, detail = count << 32 |
 * Version. */
_Use_decl_annotations_
VOID AgxwG17RenderJournalVersionRefused(PAGXW_ADAPTER Adapter, LONG Status, ULONG Site, ULONG Version)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->FirstDrawVersionRefused);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PRIVATE_DATA, Status,
                   AGXW_UNIFIED_FD_WHERE_VERSION | Site, ((ULONGLONG)count << 32) | Version);
}

/* C1 (FAILURE-MODES-user-present-path.md P5, P6): one DxgkDdiPresent call of
 * a non-GDI context. The first 16 are journalled. The first is also flushed to
 * disk at once: synchronously here when the caller is at PASSIVE with APCs
 * enabled (the caller holds no driver lock), else by the journal work item. */
_Use_decl_annotations_
VOID AgxwG17RenderJournalPresentCall(PAGXW_ADAPTER Adapter, LONG Status, ULONG Where,
                                     ULONGLONG Detail)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG count;

    if (st == NULL)
        return;
    count = InterlockedIncrement(&st->PresentCalls);
    if (count <= 0 || count > 16)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_PRESENT,
                   NT_SUCCESS(Status) ? AGXW_G17_REASON_OK : AGXW_G17_REASON_PRESENT_REFUSED,
                   Status, Where, Detail);
    if (count == 1)
    {
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
        (VOID)InterlockedExchange(&st->JournalUrgent, 1);
        AgxwG17rRequestFlush(st);
    }
}

/* C2 (P3, P6): a present packet the user-present handler took. DeviceLock
 * held, so the flush goes to the work item. The first 16, and every one whose
 * fence could not be queued. */
_Use_decl_annotations_
VOID AgxwG17RenderJournalPresentPacket(PAGXW_ADAPTER Adapter, LONG Status, ULONG Where,
                                       ULONGLONG Detail)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG count;

    if (st == NULL)
        return;
    count = InterlockedIncrement(&st->PresentPackets);
    if (NT_SUCCESS(Status) && (count <= 0 || count > 16))
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PRESENT_PACKET, Status, Where,
                   Detail);
}

/* C3: a present packet the TDR drain gate refused; counted, journalled at
 * counts 1, 2, 4, ... */
_Use_decl_annotations_
VOID AgxwG17RenderJournalPresentDrainRefused(PAGXW_ADAPTER Adapter, ULONG Flags, ULONG Fence)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->PresentDrainRefused);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PRESENT_DRAIN,
                   STATUS_INVALID_PARAMETER, Flags, ((ULONGLONG)count << 32) | Fence);
}

/* L4 (FAILURE-MODES-user-present-path-2.md Q10): a write set refused for a
 * direct primary the display references. DeviceLock held; counted, journalled
 * at counts 1, 2, 4, ... (layout at AGXW_G17_REASON_DIRECT_PRIMARY_BUSY). */
_Use_decl_annotations_
VOID AgxwG17RenderJournalDirectPrimaryBusy(PAGXW_ADAPTER Adapter, ULONG VmId, ULONG Site,
                                           BOOLEAN AllocationHeld, BOOLEAN RecordHeld,
                                           ULONGLONG GpuVa)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->DirectPrimaryBusy);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_DIRECT_PRIMARY_BUSY, STATUS_DEVICE_BUSY,
                   (VmId & 0xffu) | (AllocationHeld ? 1u << 8 : 0u) | (RecordHeld ? 1u << 9 : 0u) |
                       ((Site & 3u) << 10),
                   ((ULONGLONG)(count & 0xffffffu) << 40) | ((GpuVa >> 14) & UINT64_C(0xffffffffff)));
}

/* Part 4: a sticky-cause standard-primary flip dropped under R1 (the flip
 * worker, PASSIVE, no lock held). Counted, journalled at counts 1, 2, 4, ...
 * (layout at AGXW_G17_REASON_STICKY_DROP). */
_Use_decl_annotations_
VOID AgxwG17RenderJournalStickyDrop(PAGXW_ADAPTER Adapter, ULONG Cause, ULONG64 Generation)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->StickyDrops);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_PRESENT, AGXW_G17_REASON_STICKY_DROP, 0, Cause,
                   ((ULONGLONG)count << 32) | (Generation & 0xffffffffu));
}

/* Q12: a 16 KiB aperture table address resolved to its raw pages. DeviceLock
 * held; counted, journalled at counts 1, 2, 4, ... (layout at
 * AGXW_G17_REASON_RAW_TABLE_PAGE). */
_Use_decl_annotations_
VOID AgxwG17RenderJournalRawTablePage(PAGXW_ADAPTER Adapter, ULONG Where, ULONGLONG RawPhysical)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG frame = RawPhysical >> 14;
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->RawTablePages);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_RAW_TABLE_PAGE, 0, Where,
                   ((ULONGLONG)count << 32) | (frame > 0xffffffffu ? 0xffffffffu : frame));
}

/* Rule B: the twin reserve exhausted. DeviceLock held; counted, journalled
 * at counts 1, 2, 4, ... (layout at AGXW_G17_REASON_TWIN_RESERVE_EXHAUSTED). */
_Use_decl_annotations_
VOID AgxwG17RenderJournalTwinExhausted(PAGXW_ADAPTER Adapter, ULONG ProcessTwins, ULONG ReserveInUse,
                                       ULONG64 ProcessId)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->TwinExhaustions);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_TWIN_RESERVE_EXHAUSTED, 0,
                   (ProcessTwins > 0xffffu ? 0xffffu : ProcessTwins) |
                       ((ReserveInUse > 0xffffu ? 0xffffu : ReserveInUse) << 16),
                   ((ULONGLONG)count << 32) | (ProcessId & 0xffffffffu));
}

_Use_decl_annotations_
VOID AgxwG17RenderJournalUrgent(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st != NULL)
    {
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
        (VOID)InterlockedExchange(&st->JournalUrgent, 1);
    }
}

/* 0.20.3.0 U2b: TRUE the first time an adapter query's (type, status) pair is seen, so the caller journals it
 * then and only counts its repeats. A type of 64 or more, or an adapter without G17 state, is always new. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderJournalQueryFirst(PAGXW_ADAPTER Adapter, ULONG Type, LONG Status)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG bit;
    BOOLEAN first;
    KIRQL irql;

    if (st == NULL || Type >= 64u)
        return TRUE;
    bit = 1ull << Type;
    KeAcquireSpinLock(&st->JournalLock, &irql);
    if (NT_SUCCESS(Status))
    {
        first = (st->QaiSucceeded & bit) == 0u;
        st->QaiSucceeded |= bit;
    }
    else
    {
        first = (st->QaiFailed & bit) == 0u || st->QaiFailedStatus[Type] != Status;
        st->QaiFailed |= bit;
        st->QaiFailedStatus[Type] = Status;
    }
    KeReleaseSpinLock(&st->JournalLock, irql);
    return first;
}

/* 0.20.3.0 U2c: whether a failing adapter query writes the probe record now: on its first (type, status), then at
 * most once a second. TRUE (as released) for an adapter without G17 state. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderQueryFailureWriteDue(PAGXW_ADAPTER Adapter, BOOLEAN FirstPair)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG now, last;

    if (st == NULL)
        return TRUE;
    now = KeQueryInterruptTime();
    last = (ULONGLONG)InterlockedCompareExchange64(&st->QaiFailureLastWrite, 0, 0);
    if (!FirstPair && last != 0u && now - last < 10000000u)
        return FALSE;
    (VOID)InterlockedExchange64(&st->QaiFailureLastWrite, (LONG64)now);
    return TRUE;
}

static VOID AgxwG17rSchedulePersist(AGXW_G17R_STATE *St, struct agxw_g17_job *Job, LONG Result)
{
    /* Boot 2, L8 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md
     * L8-1..L8-4): AgxwG17SessionPersistJob makes the job it is handed the
     * one AgxwJobTrace is written from, from then on. A job never published
     * (an open refused, BUSY once the boot's one job graph is taken) never
     * replaces a published job's trace, scheduled, written or still to come:
     * the diagnosis needs the accepted job's. The refusal itself stays in the
     * journal (JOB_OPEN / JOB_OPEN_FAILED) and the refusal record. With no
     * published job yet, the refused job's trace is the only evidence: kept. */
    if (Job != NULL && !Job->published && St->PublishedJobSeen)
    {
        (VOID)InterlockedIncrement(&St->PersistRefusedKept);
        (VOID)InterlockedExchange(&St->JournalDirty, 1);
        return;
    }
    if (Job != NULL && Job->published)
        St->PublishedJobSeen = TRUE;
    St->PersistJob = Job;
    St->PersistResult = Result;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&St->PersistPending, 1);
    (VOID)InterlockedExchange(&St->JournalUrgent, 1);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    AgxwG17rRequestFlush(St);
}

/* ---- Refusal evidence (0.19.18.0, FAILURE-MODES-refusal-evidence.md) ----------------- */

#define AGXW_G17R_REFUSAL_ATTEMPTS 4

/* DeviceLock held: a command check refused, with `Evidence` (the job's
 * `refusal`, or a compute refusal the miniport made itself: framing, or no
 * render job yet). Account it in the ledger (the boot's first is kept whole,
 * the rest are counted), journal the REFUSAL line after the caller's own,
 * and arm the flush. No registry access here (P1). */
static VOID AgxwG17rNoteEvidence(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot,
                                 USHORT Ddi, uint32_t Site,
                                 const struct ntasi_kmd_uapi_cmd_header *Header,
                                 const void *Payload, uint32_t Bytes, UINT Fence, ULONG ContextId,
                                 const struct agxw_g17_job_refusal *Evidence)
{
    struct agxw_g17_refusal_origin origin;
    struct agxw_g17_refusal_note note;
    uint32_t n = 0u;

    if (Evidence == NULL || Evidence->status == 0)
        return; /* C3: not a command check */
    /* C1, L1: exactly the bytes received, header first. */
    if (Header != NULL && Bytes <= AGXW_G17R_PAYLOAD_MAX && (Bytes == 0u || Payload != NULL))
    {
        RtlCopyMemory(St->RefusalCommand, Header, sizeof(*Header));
        if (Bytes != 0u)
            RtlCopyMemory(St->RefusalCommand + sizeof(*Header), Payload, Bytes);
        n = (uint32_t)sizeof(*Header) + Bytes;
    }
    RtlZeroMemory(&origin, sizeof(origin));
    origin.site = Site;
    origin.generation = Vm->Job != NULL ? Vm->Job->generation : 0u;
    origin.fence = Fence;
    origin.vm_slot = Slot;
    origin.ttbat_context = Vm->Context;
    origin.context_id = ContextId;
    origin.ordinal = Vm->Ordinal;
    origin.first_generation = Vm->FirstGeneration;
    origin.handoff = Vm->Ordinal > 1u ? 1u : 0u;
    origin.keep_payload = St->PersistRefusedPayload ? 1u : 0u; /* L2 */
    origin.process_ordinal = AgxwProcessOrdinalLocked(St->Adapter, Vm->Process); /* K1 */
    origin.owner_pid = (uint64_t)(ULONG_PTR)AgxwProcessOwnerPidLocked(St->Adapter, Vm->Process);
    origin.interrupt_time = KeQueryInterruptTime();
    agxw_g17_refusal_account(&St->Refusals, n != 0u ? St->RefusalCommand : NULL, n, Evidence,
                             &origin, &note);
    if (note.journal)
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_REFUSAL, note.status, note.where, note.detail);
    (VOID)InterlockedExchange(&St->RefusalCountValue, (LONG)note.count);
    if (note.captured)
    {
        KeMemoryBarrier(); /* P2: the record before its flag */
        (VOID)InterlockedExchange(&St->RefusalRecordPending, 1);
    }
    (VOID)InterlockedExchange(&St->RefusalCountPending, 1);
    (VOID)InterlockedExchange(&St->JournalUrgent, 1);
    AgxwG17rRequestFlush(St);
}

/* The job's own command check refused (`Vm->Job->refusal`). */
static VOID AgxwG17rNoteRefusal(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot,
                                USHORT Ddi, uint32_t Site,
                                const struct ntasi_kmd_uapi_cmd_header *Header,
                                const void *Payload, uint32_t Bytes, UINT Fence, ULONG ContextId)
{
    if (Vm->Job == NULL)
        return;
    AgxwG17rNoteEvidence(St, Vm, Slot, Ddi, Site, Header, Payload, Bytes, Fence, ContextId,
                         &Vm->Job->refusal);
}

/* 0.19.20.0 (FAILURE-MODES-g17-compute.md F69-F71): a COMPUTE the miniport
 * refused itself (framing, or no render job yet), with the compute evidence
 * the job core would have made. `Words` = the header's barriers and size
 * (framing), else 0. */
static VOID AgxwG17rNoteComputeRefusal(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot,
                                       const struct ntasi_kmd_uapi_cmd_header *Header,
                                       const void *Payload, uint32_t Bytes, UINT Fence,
                                       ULONG ContextId, uint32_t Step, int32_t Result,
                                       int32_t Status)
{
    struct agxw_g17_job_refusal evidence;

    RtlZeroMemory(&evidence, sizeof(evidence));
    agxw_g17_job_compute_evidence(Vm->Job, Payload, Bytes, Step, Result, Status, &evidence);
    if (Step == AGXW_G17_JOB_COMPUTE_STEP_FRAMING && Header != NULL)
        evidence.command[3] = (uint64_t)Header->vdm_barrier | ((uint64_t)Header->cdm_barrier << 16) |
                              ((uint64_t)Header->size << 32);
    AgxwG17rNoteEvidence(St, Vm, Slot, AGXW_G17_DDI_SUBMIT, AGXW_G17_REFUSAL_SITE_SUBMIT, Header,
                         Payload, Bytes, Fence, ContextId, &evidence);
}

/* F107, DeviceLock held, after a render generation was published: one TIB
 * line when its tib_blocks differs from the job's previous generation (and
 * for the job's first), so a hardware journal names the tib per generation. */
static VOID AgxwG17rNoteTib(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot)
{
    const struct agxw_g17_job *job = Vm->Job;
    uint32_t gen, tib, previous;

    if (job == NULL)
        return;
    gen = job->submitted_generation != 0u ? job->submitted_generation : job->inflight_generation;
    if (gen == 0u)
        return;
    tib = (uint32_t)job->parameters.tib_blocks;
    previous = St->TibJob == job ? St->LastTib : AGXW_G17R_TIB_NONE;
    if (previous == tib)
        return;
    St->TibJob = job;
    St->LastTib = tib;
    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_TIB, STATUS_SUCCESS,
                   AGXW_G17R_WHERE(Slot, Vm->Context, 0),
                   ((ULONGLONG)gen << 32) | ((ULONGLONG)(previous & 0xffffu) << 16) |
                       (tib & 0xffffu));
}

/* 0.19.20.0 (FAILURE-MODES-g17-compute.md N2, F84), the job's read_physical:
 * the compute stream words at `Physical`, which the job translated through
 * the client VM after the translator proved the range readable. The same
 * bounded cached alias as the DMA-buffer fetch (AppleAgxWddmSubmit.c
 * AgxwSubmitReadPhysical): the UMD writes the stream through its cached Lock2
 * mapping, so a physical MmCopyMemory alias could miss dirty lines. Called
 * under DeviceLock at PASSIVE (submit, service). */
static int AgxwG17rReadPhysical(void *Context, uint64_t Physical, void *Out, uint32_t Bytes)
{
    typedef struct _AGXW_G17R_READ_MDL {
        MDL Mdl;
        PFN_NUMBER Pfn[AGXW_G17R_PAGE / PAGE_SIZE];
    } AGXW_G17R_READ_MDL;
    AGXW_G17R_READ_MDL read;
    PMDL mdl = &read.Mdl;
    PPFN_NUMBER pfns;
    const uint64_t mask = PAGE_SIZE - 1u;
    uint64_t base;
    SIZE_T offset;
    ULONG pages;
    PVOID mapped;

    AGXW_UNUSED(Context);
    if (Out == NULL || Bytes == 0u || Bytes > AGXW_G17R_PAGE ||
        KeGetCurrentIrql() > APC_LEVEL || Physical == 0u || Physical >= (UINT64_C(1) << 48) ||
        (Physical & (AGXW_G17R_PAGE - 1u)) + Bytes > AGXW_G17R_PAGE)
        return -1;
    /* The compute stream resides in the declared read set already cleaned/WC-
     * released before AgxwG17RenderSubmitLocked; try MmCopyMemory first to
     * avoid global System-PTE allocation and cross-CPU TLB shootdown IPIs. */
    {
        MM_COPY_ADDRESS copyAddr;
        SIZE_T copied = 0u;
        copyAddr.PhysicalAddress.QuadPart = (LONGLONG)Physical;
        if (NT_SUCCESS(MmCopyMemory(Out, copyAddr, Bytes, MM_COPY_MEMORY_PHYSICAL, &copied)) &&
            copied == Bytes)
            return 0;
    }
    offset = (SIZE_T)(Physical & mask);
    pages = (ULONG)((offset + Bytes + PAGE_SIZE - 1u) >> PAGE_SHIFT);
    if (pages == 0u || pages > AGXW_G17R_PAGE / PAGE_SIZE)
        return -1;
    base = Physical & ~mask;
    RtlZeroMemory(&read, sizeof(read));
    MmInitializeMdl(mdl, NULL, (SIZE_T)pages * PAGE_SIZE);
    pfns = MmGetMdlPfnArray(mdl);
    if (pfns == NULL)
        return -1;
    for (ULONG page = 0u; page < pages; page++)
        pfns[page] = (PFN_NUMBER)((base + (uint64_t)page * PAGE_SIZE) >> PAGE_SHIFT);
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    mapped = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                          NormalPagePriority | MdlMappingNoExecute);
    if (mapped == NULL)
        return -1;
    KeFlushIoBuffers(mdl, FALSE, TRUE);
    KeMemoryBarrier();
    RtlCopyMemory(Out, (const uint8_t *)mapped + offset, Bytes);
    KeMemoryBarrier();
    MmUnmapLockedPages(mapped, mdl);
    return 0;
}

/* PASSIVE, FlushOwner, no driver lock (P1): the boot's first refused command,
 * written and flushed at once (P4); the count, before the journal block so
 * the journal's urgent flush covers it. A failed write is retried at the
 * next flush (P3). */
static VOID AgxwG17rPersistRefusal(AGXW_G17R_STATE *St)
{
    const LONG record = InterlockedExchange(&St->RefusalRecordPending, 0);
    const LONG count = InterlockedExchange(&St->RefusalCountPending, 0);
    NTSTATUS status;

    if (record == 0 && count == 0)
        return;
    if (record != 0)
        St->Refusals.record.persist_attempts = (uint32_t)St->RefusalAttempts++;
    status = AgxwWriteG17RefusalEvidence(
        St->Adapter, record != 0 ? &St->Refusals.record : NULL,
        (ULONG)InterlockedCompareExchange(&St->RefusalCountValue, 0, 0), record != 0);
    if (NT_SUCCESS(status))
        return;
    if (record != 0 && St->RefusalAttempts < AGXW_G17R_REFUSAL_ATTEMPTS)
        (VOID)InterlockedExchange(&St->RefusalRecordPending, 1);
    (VOID)InterlockedExchange(&St->RefusalCountPending, 1);
}

/* REFUSALS-FATAL bug 4: the SetRoot counts, next to the journal in the
 * driver key (PASSIVE, the flush owner), once any SetRoot has been seen.
 * They survive the journal ring's wrap; the end-of-boot read takes them from
 * `reg query`. AgxwSetRootLastNumEntries is the SetRoot trace's own
 * SetRootNumEntries (the last NumEntries a SetRoot carried, -1 for none). */
static VOID AgxwG17rWriteSetRootCounts(AGXW_G17R_STATE *St, HANDLE Key)
{
    static const PCWSTR names[7] = {L"AgxwSetRootDesiredEmptyBinds", L"AgxwSetRootEntryCountMarks",
                                    L"AgxwSetRootNotReadyMarks", L"AgxwSetRootPublishFailedMarks",
                                    L"AgxwSetRootEntryCountHonoured", L"AgxwSetRootEntriesValidWhenForced",
                                    L"AgxwSetRootLastNumEntries"};
    UNICODE_STRING name;
    ULONG values[7];
    ULONG i;

    values[0] = (ULONG)InterlockedCompareExchange(&St->SetRootDesiredEmptyBinds, 0, 0);
    values[1] = (ULONG)InterlockedCompareExchange(&St->SetRootEntryCountMarks, 0, 0);
    values[2] = (ULONG)InterlockedCompareExchange(&St->SetRootNotReadyMarks, 0, 0);
    values[3] = (ULONG)InterlockedCompareExchange(&St->SetRootPublishFailedMarks, 0, 0);
    values[4] = (ULONG)InterlockedCompareExchange(&St->SetRootEntryCountHonoured, 0, 0);
    values[5] = (ULONG)InterlockedCompareExchange(&St->SetRootEntriesValidWhenForced, 0, 0);
    values[6] = (ULONG)InterlockedCompareExchange(&St->Adapter->SetRootNumEntries, 0, 0);
    if (InterlockedCompareExchange(&St->Adapter->SetRootCalls, 0, 0) == 0)
        return;
    for (i = 0; i < 7u; i++)
    {
        RtlInitUnicodeString(&name, names[i]);
        (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &values[i], (ULONG)sizeof(values[i]));
    }
}

/* Boot 2 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md W12,
 * C1-C5): counts that must survive the journal ring's wrap, as driver-key
 * REG_DWORDs next to the journal, at every journal write (PASSIVE, the flush
 * owner), from the first write on; not inside AgxwG17rWriteSetRootCounts,
 * which waits for a SetRoot. A refusal or failure makes the write urgent
 * (written and ZwFlushKey'd at once); others, at most once a second. The
 * adapter's counters are not reset by a TDR; the next boot's first journal
 * write replaces them.
 * - AgxwWalkedSlotsRetired: walked TTBAT contexts whose VM went, retired
 *   until reboot (M3's call (c)); AgxwWalkedHandOffsRefused: hand-offs
 *   refused because the retained job's context was walked.
 * - Item 17: AgxwRefusedFence{Seen,Completed,Covered,LateSilenced,Overflow}
 *   (178-fence's adapter counters); AgxwSubmitOutOfOrder (F1);
 *   AgxwNoProducerRefused, the total over the kinds (the lift's
 *   refusals, reason 45); AgxwBindsDroppedRefused (reason 40). */
static VOID AgxwG17rWriteBoot2Counts(AGXW_G17R_STATE *St, HANDLE Key)
{
    static const PCWSTR names[12] = {
        L"AgxwWalkedSlotsRetired",   L"AgxwWalkedHandOffsRefused", L"AgxwRefusedFenceSeen",
        L"AgxwRefusedFenceCompleted",   L"AgxwRefusedFenceCovered",      L"AgxwRefusedFenceLateSilenced",
        L"AgxwRefusedFenceOverflow",    L"AgxwSubmitOutOfOrder",         L"AgxwNoProducerRefused",
        L"AgxwBindsDroppedRefused",  L"AgxwPersistRefusedKept",    L"AgxwHandOffSwitches"};
    PAGXW_ADAPTER adapter = St->Adapter;
    UNICODE_STRING name;
    ULONG values[12];
    ULONG i;

    values[0] = (ULONG)InterlockedCompareExchange(&St->WalkedSlotsRetired, 0, 0);
    values[1] = (ULONG)InterlockedCompareExchange(&St->WalkedHandOffsRefused, 0, 0);
    values[2] = (ULONG)InterlockedCompareExchange(&adapter->RefusedFenceSeen, 0, 0);
    values[3] = (ULONG)InterlockedCompareExchange(&adapter->RefusedFenceCompleted, 0, 0);
    values[4] = (ULONG)InterlockedCompareExchange(&adapter->RefusedFenceCovered, 0, 0);
    values[5] = (ULONG)InterlockedCompareExchange(&adapter->RefusedFenceLateSilenced, 0, 0);
    values[6] = (ULONG)InterlockedCompareExchange(&adapter->RefusedFenceOverflow, 0, 0);
    values[7] = (ULONG)InterlockedCompareExchange(&adapter->SubmitOutOfOrder, 0, 0);
    values[8] = 0u;
    for (i = 0; i < AGXW_UNIFIED_NP_KINDS; i++)
        values[8] += (ULONG)InterlockedCompareExchange(&adapter->J813NoProducerRefused[i], 0, 0);
    values[9] = (ULONG)InterlockedCompareExchange(&St->BindsDroppedRefused, 0, 0);
    values[10] = (ULONG)InterlockedCompareExchange(&St->PersistRefusedKept, 0, 0); /* L8 */
    values[11] = (ULONG)InterlockedCompareExchange(&St->HandOffSwitches, 0, 0);
    for (i = 0; i < RTL_NUMBER_OF(values); i++)
    {
        RtlInitUnicodeString(&name, names[i]);
        (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &values[i], (ULONG)sizeof(values[i]));
    }
}

/* 0.48.0.0: Pure-integer IEEE-754 binary32 -> deci-Celsius (no kernel FPU)
 * and passive 1 Hz SMC GPU temperature/thermal-cap reader (Tg04 + TVD0). */
static const GUID AgxwG17rSmcGuid = {
    0x7f3ea6f2u, 0x96a4u, 0x4c0fu,
    { 0xb6u, 0xa8u, 0x2au, 0x8au, 0x55u, 0xe0u, 0xbeu, 0x26u }
};

typedef struct _AGXW_G17R_SMC_IN {
    ULONG Version;
    ULONG Function;
    UCHAR Key[4];
    ULONG Size;
    ULONG FanIndex;
    ULONG TargetRpmBits;
} AGXW_G17R_SMC_IN;

typedef struct _AGXW_G17R_SMC_OUT {
    ULONG SessionUp;
    ULONG Crashed;
    ULONGLONG ShmemAddress;
    ULONG NotificationCount;
    ULONG LastResultCode;
    ULONGLONG ConnectedMask;
    ULONG Size;
    UCHAR Data[32];
    ULONG KeySize;
    UCHAR KeyTypeCode[4];
    ULONG KeyFlags;
} AGXW_G17R_SMC_OUT;

static BOOLEAN AgxwG17rSmcFloatToDeciC(ULONG Bits, LONG *OutDeciC)
{
    ULONG sign = (Bits >> 31) & 1u;
    LONG expRaw = (LONG)((Bits >> 23) & 0xFFu);
    ULONG frac = Bits & 0x7FFFFFu;
    LONG exp;
    ULONGLONG sig, deci;

    if (OutDeciC == NULL || sign != 0u || expRaw == 0 || expRaw == 0xFF)
        return FALSE;
    exp = expRaw - 127;
    if (exp < 2 || exp > 8)
        return FALSE;
    sig = (1ULL << 23) | (ULONGLONG)frac;
    deci = (((sig * 10ULL) << (ULONG)exp) + (1ULL << 22)) >> 23;
    if (deci < 50ULL || deci > 1350ULL)
        return FALSE;
    *OutDeciC = (LONG)deci;
    return TRUE;
}

static BOOLEAN AgxwG17rSmcFloatToScaled(ULONG Bits, ULONG Scale, ULONG MaxOut, ULONG *OutVal)
{
    ULONG sign = (Bits >> 31) & 1u;
    LONG expRaw = (LONG)((Bits >> 23) & 0xFFu);
    ULONG frac = Bits & 0x7FFFFFu;
    LONG shift;
    ULONGLONG num;

    if (OutVal == NULL || sign != 0u || expRaw == 0xFF)
        return FALSE;
    if (expRaw == 0)
    {
        *OutVal = 0u;
        return TRUE;
    }
    shift = expRaw - 127 - 23;
    num = ((1ULL << 23) | (ULONGLONG)frac) * (ULONGLONG)Scale;
    if (shift >= 0)
    {
        if (shift > 30)
            return FALSE;
        num <<= (ULONG)shift;
    }
    else
    {
        ULONG rshift = (ULONG)(-shift);
        if (rshift >= 63u)
            num = 0u;
        else
            num = (num + (1ULL << (rshift - 1u))) >> rshift;
    }
    if (num > (ULONGLONG)MaxOut)
        return FALSE;
    *OutVal = (ULONG)num;
    return TRUE;
}

static BOOLEAN AgxwG17rReadSmcFloatBits(PFILE_OBJECT FileObj, PDEVICE_OBJECT DevObj,
                                        const char Key[4], ULONG *OutBits,
                                        BOOLEAN *OutIoctlFailed)
{
    AGXW_G17R_SMC_IN inBuf;
    AGXW_G17R_SMC_OUT outBuf;
    IO_STATUS_BLOCK iosb;
    KEVENT evt;
    PIRP irp;
    NTSTATUS status;

    if (OutIoctlFailed != NULL)
        *OutIoctlFailed = FALSE;
    RtlZeroMemory(&inBuf, sizeof(inBuf));
    RtlZeroMemory(&outBuf, sizeof(outBuf));
    inBuf.Version = 3u;
    inBuf.Function = 2u; /* APPLE_SMCGPIO_DIAG_READ_KEY */
    inBuf.Key[0] = (UCHAR)Key[0];
    inBuf.Key[1] = (UCHAR)Key[1];
    inBuf.Key[2] = (UCHAR)Key[2];
    inBuf.Key[3] = (UCHAR)Key[3];
    inBuf.Size = 4u;

    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(0x480008u, DevObj, &inBuf, sizeof(inBuf),
                                        &outBuf, sizeof(outBuf), FALSE, &evt, &iosb);
    if (irp == NULL)
    {
        if (OutIoctlFailed != NULL)
            *OutIoctlFailed = TRUE;
        return FALSE;
    }
    IoGetNextIrpStackLocation(irp)->FileObject = FileObj;
    status = IoCallDriver(DevObj, irp);
    if (status == STATUS_PENDING)
    {
        (VOID)KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    if (!NT_SUCCESS(status))
    {
        if (OutIoctlFailed != NULL && status != STATUS_UNSUCCESSFUL)
            *OutIoctlFailed = TRUE;
        return FALSE;
    }
    if (outBuf.Size < 4u)
        return FALSE;
    *OutBits = (ULONG)outBuf.Data[0] | ((ULONG)outBuf.Data[1] << 8) |
               ((ULONG)outBuf.Data[2] << 16) | ((ULONG)outBuf.Data[3] << 24);
    return TRUE;
}

static BOOLEAN AgxwG17rReadSmcKeyTemp(PFILE_OBJECT FileObj, PDEVICE_OBJECT DevObj,
                                     const char Key[4], LONG *OutDeciC,
                                     BOOLEAN *OutIoctlFailed)
{
    ULONG bits = 0u;
    if (!AgxwG17rReadSmcFloatBits(FileObj, DevObj, Key, &bits, OutIoctlFailed))
        return FALSE;
    return AgxwG17rSmcFloatToDeciC(bits, OutDeciC);
}

/* PASSIVE_LEVEL only; called exclusively by the serialized SMC worker or
 * AgxwG17RenderStopThermal after SmcPollPending has drained to 0. */
static VOID AgxwG17rCloseSmcHandle(AGXW_G17R_STATE *St)
{
    if (St == NULL)
        return;
    if (St->SmcFileObj != NULL)
    {
        ObDereferenceObject(St->SmcFileObj);
        St->SmcFileObj = NULL;
    }
    St->SmcDevObj = NULL;
    if (St->SmcHandle != NULL)
    {
        ZwClose(St->SmcHandle);
        St->SmcHandle = NULL;
    }
}

/* PASSIVE_LEVEL, DelayedWorkQueue worker only (serialized by SmcPollPending).
 * Keeps the AppleSmcGpio handle cached across 1 s polls and re-opens only when
 * NULL or after an IOCTL failure so neither completion nor submit threads stall. */
static VOID AgxwG17rPollSmcThermal(AGXW_G17R_STATE *St)
{
    static const ULONG kCapsFanless[4] = { AGXW_G17_EFFORT_MAX, 0xB000u, 0x5000u, 0x0000u };
    static const ULONG kCapsActive[4]  = { AGXW_G17_EFFORT_MAX, 0xD000u, 0x7000u, 0x0000u };
    ULONGLONG now;
    LONG gpuDc = 0, dieDc = 0, hotDc = 0, lvl;
    BOOLEAN gotGpu = FALSE, gotDie = FALSE;
    BOOLEAN gpuIoctlFail = FALSE, dieIoctlFail = FALSE;

    if (St == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    now = KeQueryInterruptTime();
    (VOID)InterlockedExchange64(&St->LastSmcPoll, (LONG64)now);

    if (St->SmcHandle == NULL)
    {
        PZZWSTR links = NULL;
        if (NT_SUCCESS(IoGetDeviceInterfaces(&AgxwG17rSmcGuid, NULL, 0u, &links)) &&
            links != NULL && links[0] != L'\0')
        {
            UNICODE_STRING path;
            OBJECT_ATTRIBUTES oa;
            IO_STATUS_BLOCK iosb;
            HANDLE handle = NULL;
            PFILE_OBJECT fileObj = NULL;

            RtlInitUnicodeString(&path, links);
            InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                                       NULL, NULL);
            if (NT_SUCCESS(ZwCreateFile(&handle, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE,
                                        &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                        FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0u)))
            {
                if (NT_SUCCESS(ObReferenceObjectByHandle(handle, 0, *IoFileObjectType, KernelMode,
                                                         (PVOID *)&fileObj, NULL)))
                {
                    St->SmcHandle = handle;
                    St->SmcFileObj = fileObj;
                    St->SmcDevObj = IoGetRelatedDeviceObject(fileObj);
                }
                else
                {
                    ZwClose(handle);
                }
            }
        }
        if (links != NULL)
            ExFreePool(links);
    }

    if (St->SmcFileObj != NULL && St->SmcDevObj != NULL)
    {
        static const char *const kGpuKeys[] = { "Tg04", "Tg0C", "Tg16", "Tg21", "Tg33" };
        static const char *const kDieKeys[] = { "TVD0", "Tp3P", "Tf06", "Tf16", "Tf26", "Tf36", "Tf46" };
        ULONG i, bits = 0u, val = 0u;
        ULONG maxFan = 0u, maxFanCap = 0u;
        BOOLEAN anyIoctlFail = FALSE;

        for (i = 0u; i < RTL_NUMBER_OF(kGpuKeys); i++)
        {
            LONG dc = 0;
            BOOLEAN fail = FALSE;
            if (AgxwG17rReadSmcKeyTemp(St->SmcFileObj, St->SmcDevObj, kGpuKeys[i], &dc, &fail))
            {
                if (!gotGpu || dc > gpuDc)
                    gpuDc = dc;
                gotGpu = TRUE;
            }
            if (fail)
                anyIoctlFail = TRUE;
        }
        for (i = 0u; i < RTL_NUMBER_OF(kDieKeys); i++)
        {
            LONG dc = 0;
            BOOLEAN fail = FALSE;
            if (AgxwG17rReadSmcKeyTemp(St->SmcFileObj, St->SmcDevObj, kDieKeys[i], &dc, &fail))
            {
                if (!gotDie || dc > dieDc)
                    dieDc = dc;
                gotDie = TRUE;
            }
            if (fail)
                anyIoctlFail = TRUE;
        }
        /* When GPU thermal diodes are unpowered (0/-2.75 C on G15C idle), mirror
         * the live SoC die hotspot so GpuTempDeciC never drops to 0. */
        if (!gotGpu && gotDie)
        {
            gpuDc = dieDc;
            gotGpu = TRUE;
        }
        /* Read live fan RPMs (F0Ac/F1Ac) and max rated RPM (F0Mx/F1Mx) + PSTR power. */
        if (AgxwG17rReadSmcFloatBits(St->SmcFileObj, St->SmcDevObj, "F0Ac", &bits, NULL) &&
            AgxwG17rSmcFloatToScaled(bits, 1u, 20000u, &val) && val > maxFan)
            maxFan = val;
        if (AgxwG17rReadSmcFloatBits(St->SmcFileObj, St->SmcDevObj, "F1Ac", &bits, NULL) &&
            AgxwG17rSmcFloatToScaled(bits, 1u, 20000u, &val) && val > maxFan)
            maxFan = val;
        (VOID)InterlockedExchange(&St->SmcFanRpm, (LONG)maxFan);
        if (InterlockedCompareExchange(&St->SmcMaxFanRpm, 0, 0) == 0)
        {
            if (AgxwG17rReadSmcFloatBits(St->SmcFileObj, St->SmcDevObj, "F0Mx", &bits, NULL) &&
                AgxwG17rSmcFloatToScaled(bits, 1u, 20000u, &val) && val > maxFanCap)
                maxFanCap = val;
            if (AgxwG17rReadSmcFloatBits(St->SmcFileObj, St->SmcDevObj, "F1Mx", &bits, NULL) &&
                AgxwG17rSmcFloatToScaled(bits, 1u, 20000u, &val) && val > maxFanCap)
                maxFanCap = val;
            if (maxFanCap != 0u)
                (VOID)InterlockedExchange(&St->SmcMaxFanRpm, (LONG)maxFanCap);
        }
        if (AgxwG17rReadSmcFloatBits(St->SmcFileObj, St->SmcDevObj, "PSTR", &bits, NULL) &&
            AgxwG17rSmcFloatToScaled(bits, 10u, 5000u, &val))
            (VOID)InterlockedExchange(&St->SmcPowerDeciW, (LONG)val);

        gpuIoctlFail = anyIoctlFail;
        dieIoctlFail = FALSE;
        if (gpuIoctlFail || dieIoctlFail || (!gotGpu && !gotDie))
            AgxwG17rCloseSmcHandle(St);
    }

    if (gotGpu)
        (VOID)InterlockedExchange(&St->GpuTempDeciC, gpuDc);
    if (gotDie)
        (VOID)InterlockedExchange(&St->DieTempDeciC, dieDc);
    if (gotGpu || gotDie)
    {
        BOOLEAN activeFans = (InterlockedCompareExchange(&St->SmcMaxFanRpm, 0, 0) > 0);
        LONG tWarm = activeFans ? 920 : 860;
        LONG tHot  = activeFans ? 960 : 910;
        LONG tCrit = activeFans ? 1000 : 950;
        LONG hWarm = activeFans ? 880 : 820;
        LONG hHot  = activeFans ? 920 : 870;
        LONG hCrit = activeFans ? 960 : 910;
        const ULONG *caps = activeFans ? kCapsActive : kCapsFanless;

        hotDc = gpuDc > dieDc ? gpuDc : dieDc;
        lvl = InterlockedCompareExchange(&St->ThermalLevel, 0, 0);
        if (hotDc >= tCrit)
            lvl = 3;
        else if (hotDc >= tHot && lvl < 2)
            lvl = 2;
        else if (hotDc >= tWarm && lvl < 1)
            lvl = 1;
        if (lvl == 3 && hotDc <= hCrit)
            lvl = 2;
        if (lvl == 2 && hotDc <= hHot)
            lvl = 1;
        if (lvl == 1 && hotDc <= hWarm)
            lvl = 0;
        (VOID)InterlockedExchange(&St->ThermalLevel, lvl);
        (VOID)InterlockedExchange(&St->ThermalEffortCap, (LONG)caps[lvl]);
    }
}

static VOID AgxwG17rSmcPollWorker(PDEVICE_OBJECT IoObject, PVOID Context)
{
    AGXW_G17R_STATE *st = (AGXW_G17R_STATE *)Context;

    UNREFERENCED_PARAMETER(IoObject);
    if (st == NULL)
        return;
    if (InterlockedCompareExchange(&st->SmcPollStopping, 0, 0) == 0)
        AgxwG17rPollSmcThermal(st);
    if (InterlockedCompareExchange(&st->SmcPollStopping, 0, 0) != 0)
        AgxwG17rCloseSmcHandle(st);
    (VOID)InterlockedExchange(&st->SmcPollPending, 0);
}

/* Any IRQL <= DISPATCH_LEVEL, lock-free: schedule the low-priority 1 Hz SMC
 * thermal poll onto DelayedWorkQueue without ever blocking the realtime
 * completion thread or submit/journal callers. */
static VOID AgxwG17rQueueSmcThermal(AGXW_G17R_STATE *St)
{
    ULONGLONG now;
    ULONGLONG last;

    if (St == NULL || St->SmcPollWorkItem == NULL)
        return;
    if (InterlockedCompareExchange(&St->SmcPollStopping, 0, 0) != 0)
        return;
    now = KeQueryInterruptTime();
    last = (ULONGLONG)InterlockedCompareExchange64(&St->LastSmcPoll, 0, 0);
    if (last != 0u && now >= last && now - last < 10000000ULL)
        return;
    if (InterlockedCompareExchange(&St->SmcPollPending, 1, 0) != 0)
        return;
    if (InterlockedCompareExchange(&St->SmcPollStopping, 0, 0) != 0)
    {
        (VOID)InterlockedExchange(&St->SmcPollPending, 0);
        return;
    }
    IoQueueWorkItem(St->SmcPollWorkItem, AgxwG17rSmcPollWorker, DelayedWorkQueue, St);
}

/* PASSIVE_LEVEL, idempotent teardown: stop queueing SMC thermal polls, drain
 * any in-flight DelayedWorkQueue worker, and close the cached SMC handle. */
_Use_decl_annotations_
VOID AgxwG17RenderStopThermal(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG deadline;

    if (st == NULL)
        return;
    (VOID)InterlockedExchange(&st->SmcPollStopping, 1);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    deadline = KeQueryInterruptTime() + 5000ULL * 10000ULL;
    while (InterlockedCompareExchange(&st->SmcPollPending, 0, 0) != 0)
    {
        LARGE_INTEGER step;
        if (KeQueryInterruptTime() >= deadline)
            return;
        step.QuadPart = -10000ll; /* 1 ms */
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &step);
    }
    AgxwG17rCloseSmcHandle(st);
}

static VOID AgxwG17rWriteIrqCounts(AGXW_G17R_STATE *St, PAGXW_ADAPTER Adapter, HANDLE Key)
{
    static const PCWSTR names[74] = {
        L"AgxwIrqCount",        L"AgxwIrqArmed",        L"AgxwIsrEntries",
        L"AgxwIsrClaims",       L"AgxwIsrUnclaimed",    L"AgxwIsrGfxMsgs",
        L"AgxwIsrGfx1Msgs",     L"AgxwIsrWakeDpc",      L"AgxwIsrOverflow",
        L"AgxwPollFires",       L"AgxwPollArms",        L"AgxwTaInlineHits",
        L"AgxwTaInlineMisses",  L"AgxwHandoffFastHits", L"AgxwObjCheckSkip",
        L"AgxwObjCheckFull",    L"AgxwSubmitAvgUs",     L"AgxwSubmitMaxUs",
        L"AgxwPrepAvgUs",       L"AgxwTaAvgUs",         L"AgxwFragAvgUs",
        L"AgxwPerfState",       L"AgxwPerfUpdates",     L"AgxwIrqToSvcAvgUs",
        L"AgxwHwTaAvgTicks",    L"AgxwHwFragAvgTicks",  L"AgxwDrawSettleHits",
        L"AgxwTicksPerUs",      L"AgxwCompThreadWakes", L"AgxwFragDbToIrqAvgUs",
        L"AgxwPmcRaised",       L"AgxwPmcStatus",       L"AgxwTaPollHits",
        L"AgxwTaPollMisses",    L"AgxwPendingHits",     L"AgxwPendingPeak",
        L"AgxwIrqLevels",       L"AgxwIrqVectors",      L"AgxwSyncMsg",
        L"AgxwSyncProbeIrql",   L"AgxwIsrIrql",         L"AgxwDiagIsrState",
        L"AgxwDiagIsrEnters",   L"AgxwDiagIsrExits",    L"AgxwDiagSyncState",
        L"AgxwActualPstate",    L"AgxwTgtPstate",       L"AgxwFreqMhz",
        L"AgxwLimiterMask",     L"AgxwGpuPowerMw",      L"AgxwEffort",
        L"AgxwGpuTempDeciC",    L"AgxwApertureMb",      L"AgxwUmaSlabsLive",
        L"AgxwUmaSlabsPeak",    L"AgxwUmaSlabsLeased",  L"AgxwUmaSlabsFreed",
        L"AgxwUmaSharedHits",   L"AgxwUmaRetirePending",L"AgxwThermLevel",
        L"AgxwDieTempDeciC",    L"AgxwPipelineHits",    L"AgxwTargetGeomSwitches",
        L"AgxwPrepTargetAvgUs", L"AgxwHwTaToFragGapAvgTicks",
        L"AgxwHwSpanAvgTicks",  L"AgxwTargetCacheHits", L"AgxwTargetCacheMisses",
        L"AgxwHwComputeAvgTicks", L"AgxwLimiterLimit",  L"AgxwFreqF32",
        L"AgxwFaultPid",         L"AgxwHwComputeCount", L"AgxwHwComputeTotalMs"};
    UNICODE_STRING name;
    ULONG values[74];
    struct agxw_g17_perf_snapshot perf;
    LONG64 cnt, totalUs, prepCnt, prepUs, prepTgtCnt, prepTgtUs, taCnt, taUs, fragCnt, fragUs;
    LONG64 irqCnt, irqUs, hwTaCnt, hwTaTicks, hwFragCnt, hwFragTicks, dbIrqCnt, dbIrqUs;
    LONG64 hwGapCnt, hwGapTicks, hwSpanCnt, hwSpanTicks, hwCompCnt, hwCompTicks;
    ULONG pmcRaised = 0u;
    LONG pmcStatus = 0;
    ULONG i;

    cnt = InterlockedCompareExchange64(&St->SubmitRetireCount, 0, 0);
    totalUs = InterlockedCompareExchange64(&St->SubmitRetireTotalUs, 0, 0);
    prepCnt = InterlockedCompareExchange64(&St->PrepCount, 0, 0);
    prepUs = InterlockedCompareExchange64(&St->PrepTotalUs, 0, 0);
    prepTgtCnt = InterlockedCompareExchange64(&St->PrepTargetCount, 0, 0);
    prepTgtUs = InterlockedCompareExchange64(&St->PrepTargetTotalUs, 0, 0);
    taCnt = InterlockedCompareExchange64(&St->TaCount, 0, 0);
    taUs = InterlockedCompareExchange64(&St->TaTotalUs, 0, 0);
    fragCnt = InterlockedCompareExchange64(&St->FragCount, 0, 0);
    fragUs = InterlockedCompareExchange64(&St->FragTotalUs, 0, 0);
    irqCnt = InterlockedCompareExchange64(&St->IrqToSvcCount, 0, 0);
    irqUs = InterlockedCompareExchange64(&St->IrqToSvcTotalUs, 0, 0);
    hwTaCnt = InterlockedCompareExchange64(&St->HwTaCount, 0, 0);
    hwTaTicks = InterlockedCompareExchange64(&St->HwTaTotalTicks, 0, 0);
    hwFragCnt = InterlockedCompareExchange64(&St->HwFragCount, 0, 0);
    hwFragTicks = InterlockedCompareExchange64(&St->HwFragTotalTicks, 0, 0);
    hwGapCnt = InterlockedCompareExchange64(&St->HwTaToFragGapCount, 0, 0);
    hwGapTicks = InterlockedCompareExchange64(&St->HwTaToFragGapTotalTicks, 0, 0);
    hwSpanCnt = InterlockedCompareExchange64(&St->HwSpanCount, 0, 0);
    hwSpanTicks = InterlockedCompareExchange64(&St->HwSpanTotalTicks, 0, 0);
    hwCompCnt = InterlockedCompareExchange64(&St->HwComputeCount, 0, 0);
    hwCompTicks = InterlockedCompareExchange64(&St->HwComputeTotalTicks, 0, 0);
    dbIrqCnt = InterlockedCompareExchange64(&St->FragDbToIrqCount, 0, 0);
    dbIrqUs = InterlockedCompareExchange64(&St->FragDbToIrqTotalUs, 0, 0);
    AgxwG17SessionPmcCounters(Adapter, &pmcRaised, &pmcStatus);
    values[0] = Adapter->J813InterruptCount;
    values[1] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqArmed, 0, 0);
    values[2] = (ULONG)InterlockedCompareExchange(&Adapter->IsrEntries, 0, 0);
    values[3] = (ULONG)InterlockedCompareExchange(&Adapter->IsrClaims, 0, 0);
    values[4] = (ULONG)InterlockedCompareExchange(&Adapter->IsrUnclaimedEntries, 0, 0);
    values[5] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqMessages[0], 0, 0);
    values[6] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqMessages[1], 0, 0);
    values[7] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqWakeDpc, 0, 0);
    values[8] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqOverflow, 0, 0);
    values[9] = (ULONG)InterlockedCompareExchange(&Adapter->HardwareCompletionPollFireCount, 0, 0);
    values[10] = (ULONG)InterlockedCompareExchange(&Adapter->HardwareCompletionPollArmCount, 0, 0);
    values[11] = (ULONG)InterlockedCompareExchange(&St->TaInlineHits, 0, 0);
    values[12] = (ULONG)InterlockedCompareExchange(&St->TaInlineMisses, 0, 0);
    values[13] = (ULONG)InterlockedCompareExchange(&St->HandoffFastHits, 0, 0);
    values[14] = (ULONG)InterlockedCompareExchange(&St->ObjectsCheckSkipped, 0, 0);
    values[15] = (ULONG)InterlockedCompareExchange(&St->ObjectsCheckFull, 0, 0);
    values[16] = cnt > 0 ? (ULONG)(totalUs / cnt) : 0u;
    values[17] = (ULONG)InterlockedCompareExchange(&St->SubmitRetireMaxUs, 0, 0);
    values[18] = prepCnt > 0 ? (ULONG)(prepUs / prepCnt) : 0u;
    values[19] = taCnt > 0 ? (ULONG)(taUs / taCnt) : 0u;
    values[20] = fragCnt > 0 ? (ULONG)(fragUs / fragCnt) : 0u;
    values[21] = St->Boot != NULL ? St->Boot->perf.last_state : 0u;
    values[22] = St->Boot != NULL ? St->Boot->perf.updates : 0u;
    values[23] = irqCnt > 0 ? (ULONG)(irqUs / irqCnt) : 0u;
    values[24] = hwTaCnt > 0 ? (ULONG)(hwTaTicks / hwTaCnt) : 0u;
    values[25] = hwFragCnt > 0 ? (ULONG)(hwFragTicks / hwFragCnt) : 0u;
    values[26] = (ULONG)InterlockedCompareExchange(&St->DrawSettleHits, 0, 0);
    values[27] = St->Boot != NULL ? St->Boot->ticks_per_us : 0u;
    values[28] = (ULONG)AgxwCompletionThreadWakeCount(Adapter);
    values[29] = dbIrqCnt > 0 ? (ULONG)(dbIrqUs / dbIrqCnt) : 0u;
    values[30] = pmcRaised;
    values[31] = (ULONG)pmcStatus;
    values[32] = (ULONG)InterlockedCompareExchange(&St->TaPollHits, 0, 0);
    values[33] = (ULONG)InterlockedCompareExchange(&St->TaPollMisses, 0, 0);
    values[34] = (ULONG)InterlockedCompareExchange(&St->PendingQueueHits, 0, 0);
    values[35] = (ULONG)InterlockedCompareExchange(&St->PendingQueuePeak, 0, 0);
    values[36] = ((Adapter->J813InterruptLevel[1] & 0xffffu) << 16) |
                 (Adapter->J813InterruptLevel[0] & 0xffffu);
    values[37] = ((Adapter->J813InterruptVector[1] & 0xffffu) << 16) |
                 (Adapter->J813InterruptVector[0] & 0xffffu);
    values[38] = Adapter->J813SyncMessageNumber;
    values[39] = Adapter->J813SyncProbeIrqlMask;
    values[40] = (ULONG)InterlockedCompareExchange(&Adapter->J813IsrIrqlMask, 0, 0);
    AgxwG17DiagGet(&values[41], &values[42], &values[43], &values[44]);
    RtlZeroMemory(&perf, sizeof(perf));
    if (St->Boot != NULL)
        (VOID)agxw_g17_boot_read_perf(St->Boot, &perf);
    values[45] = perf.actual_pstate;
    values[46] = perf.tgt_pstate;
    values[47] = perf.freq_mhz;
    values[48] = perf.limiter_mask;
    values[49] = perf.gpu_power_mw;
    values[50] = perf.effort;
    values[51] = (ULONG)InterlockedCompareExchange(&St->GpuTempDeciC, 0, 0);
    values[52] = (ULONG)(Adapter->ApertureSegmentSize / (1024u * 1024u));
    values[53] = (ULONG)InterlockedCompareExchange(&St->UmaSlabsLive, 0, 0);
    values[54] = (ULONG)InterlockedCompareExchange(&St->UmaSlabsPeak, 0, 0);
    values[55] = (ULONG)InterlockedCompareExchange(&St->UmaSlabsLeased, 0, 0);
    values[56] = (ULONG)InterlockedCompareExchange(&St->UmaSlabsFreed, 0, 0);
    values[57] = (ULONG)InterlockedCompareExchange(&St->UmaSharedHits, 0, 0);
    values[58] = (ULONG)InterlockedCompareExchange(&St->UmaRetirePending, 0, 0);
    values[59] = (ULONG)InterlockedCompareExchange(&St->ThermalLevel, 0, 0);
    values[60] = (ULONG)InterlockedCompareExchange(&St->DieTempDeciC, 0, 0);
    values[61] = (ULONG)InterlockedCompareExchange(&St->PipelineHits, 0, 0);
    values[62] = (ULONG)InterlockedCompareExchange(&St->TargetGeomSwitches, 0, 0);
    values[63] = prepTgtCnt > 0 ? (ULONG)(prepTgtUs / prepTgtCnt) : 0u;
    values[64] = hwGapCnt > 0 ? (ULONG)(hwGapTicks / hwGapCnt) : 0u;
    values[65] = hwSpanCnt > 0 ? (ULONG)(hwSpanTicks / hwSpanCnt) : 0u;
    values[66] = (ULONG)InterlockedCompareExchange(&St->TargetCacheHits, 0, 0);
    values[67] = (ULONG)InterlockedCompareExchange(&St->TargetCacheMisses, 0, 0);
    values[68] = hwCompCnt > 0 ? (ULONG)(hwCompTicks / hwCompCnt) : 0u;
    values[69] = perf.limiter_limit;
    values[70] = perf.freq_f32_bits;
    values[71] = (ULONG)InterlockedCompareExchange(&St->FaultPid, 0, 0);
    values[72] = hwCompCnt > (LONG64)MAXULONG ? MAXULONG : (ULONG)hwCompCnt;
    {
        const LONG64 ticksPerMs = (St->Boot != NULL && St->Boot->config.is_g15c != 0u)
                                      ? 24000ll
                                      : ((St->Boot != NULL && St->Boot->ticks_per_us != 0u)
                                             ? ((LONG64)St->Boot->ticks_per_us * 1000ll)
                                             : 0ll);
        values[73] = (ticksPerMs > 0) ? (ULONG)(hwCompTicks / ticksPerMs) : 0u;
    }
    for (i = 0; i < RTL_NUMBER_OF(values); i++)
    {
        RtlInitUnicodeString(&name, names[i]);
        (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &values[i], (ULONG)sizeof(values[i]));
    }
}

/* DeviceLock held: mirror whether the fence ring's head needs a 250 us
 * fast-poll retry (previous notification failed under C4, or a faulted fence
 * was staged outside AgxwG17RenderService). Normal FENCE_RETIRED heads are
 * notified immediately by AgxwG17RenderService on the next line; marking them
 * pending here caused concurrent submits during AgxwG17rNotify to promote the
 * 50 ms watchdog into a 250 us high-resolution timer storm. */
static VOID AgxwG17rSyncHeadNotifyLocked(AGXW_G17R_STATE *St)
{
    LONG ready = 0;

    if (St == NULL)
        return;
    if (St->Fences.count != 0u)
    {
        const struct agxw_vm_g17_fence *head = &St->Fences.entries[St->Fences.head];
        if (head->notify_failed != 0u ||
            head->state == AGXW_VM_G17_FENCE_FAULTED)
            ready = 1;
    }
    (VOID)InterlockedExchange(&St->HeadNotifyPending, ready);
}

static VOID AgxwG17rSyncFastPollLocked(AGXW_G17R_STATE *St)
{
    struct agxw_g17_job *taJob = NULL;
    LONG need = 0;

    if (St == NULL)
        return;
    if (St->SharedContext != 0u)
    {
        if (St->InflightSlot != 0u && St->InflightSlot < AGXW_G17R_SLOTS)
        {
            struct agxw_g17_job *job = St->Vm[St->InflightSlot].Job;
            if (job != NULL && job->inflight_phase == AGXW_G17_JOB_PHASE_TA)
            {
                taJob = job;
                need = 1;
            }
            if (job != NULL &&
                (job->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE_INSTALL ||
                 agxw_g17_job_needs_settle(job) != 0))
                need = 2;
        }
    }
    else
    {
        for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
        {
            struct agxw_g17_job *job = St->Vm[v].Job;
            if (St->Vm[v].Inflight && job != NULL &&
                job->inflight_phase == AGXW_G17_JOB_PHASE_TA)
            {
                taJob = job;
                if (need < 1)
                    need = 1;
            }
            if (St->Vm[v].Inflight && job != NULL &&
                (job->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE_INSTALL ||
                 agxw_g17_job_needs_settle(job) != 0))
            {
                need = 2;
                break;
            }
        }
    }
    if (taJob != NULL)
    {
        St->TaWatchJob = taJob;
        (VOID)InterlockedExchange(&St->TaWatchOuterHead, (LONG)taJob->outer_head);
        KeMemoryBarrier();
        (VOID)InterlockedExchange(&St->TaWatchActive, 1);
    }
    else
    {
        (VOID)InterlockedExchange(&St->TaWatchActive, 0);
    }
    (VOID)InterlockedExchange(&St->FastPollNeeded, need);
    AgxwG17rSyncHeadNotifyLocked(St);
}

_Use_decl_annotations_
VOID AgxwG17RenderFlushJournal(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    HANDLE key = NULL;
    UNICODE_STRING name;
    KIRQL irql;
    NTSTATUS status;
    LONG urgent;
    ULONGLONG now;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedCompareExchange(&st->FlushOwner, 1, 0) != 0)
        return; /* the owner writes; the flags stay set for the next flush */
    /* Refusals and failures are written and flushed at once; counters and
     * milestones at most once a second, so the 2 ms poll and the submit path
     * never sit in the registry. */
    urgent = InterlockedExchange(&st->JournalUrgent, 0);
    now = KeQueryInterruptTime();
    /* 0.19.18.0: the refusal record first, so a bugcheck that follows the
     * journal write still finds it (FAILURE-MODES-refusal-evidence.md P4). */
    AgxwG17rPersistRefusal(st);
    if (urgent == 0 &&
        now - (ULONGLONG)InterlockedCompareExchange64(&st->JournalLastWrite, 0, 0) <
            10000000u)
    {
        if (InterlockedExchange(&st->PersistPending, 0) != 0)
            AgxwG17SessionPersistJob(Adapter, st->PersistJob, st->PersistResult);
        (VOID)InterlockedExchange(&st->FlushOwner, 0);
        return;
    }
    if (InterlockedExchange(&st->JournalDirty, 0) != 0 || urgent != 0)
    {
        AgxwG17rQueueSmcThermal(st);
        (VOID)InterlockedExchange64(&st->JournalLastWrite, (LONG64)now);
        KeAcquireSpinLock(&st->JournalLock, &irql);
        st->Journal.lost = (uint32_t)InterlockedCompareExchange(&st->Lost, 0, 0);
        st->Journal.inflight = (uint32_t)InterlockedCompareExchange(&st->Outstanding, 0, 0);
        st->Journal.shadow_live = (uint32_t)InterlockedCompareExchange(&st->ShadowLive, 0, 0);
        st->Journal.shadow_leases = (uint32_t)InterlockedCompareExchange(&st->ShadowLeases, 0, 0);
        st->Journal.flush_tlb = (uint32_t)InterlockedCompareExchange(&st->FlushTlb, 0, 0);
        RtlCopyMemory(&st->JournalCopy, &st->Journal, sizeof(st->JournalCopy));
        KeReleaseSpinLock(&st->JournalLock, irql);
        status = IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                         KEY_WRITE, &key);
        if (NT_SUCCESS(status))
        {
            RtlInitUnicodeString(&name, L"AgxwDdiJournal");
            status = ZwSetValueKey(key, &name, 0, REG_BINARY, &st->JournalCopy,
                                   (ULONG)sizeof(st->JournalCopy));
            AgxwG17rWriteSetRootCounts(st, key);
            AgxwG17rWriteBoot2Counts(st, key);
            AgxwG17rWriteIrqCounts(st, Adapter, key);
            if (urgent != 0)
                (VOID)ZwFlushKey(key);
            ZwClose(key);
        }
        if (NT_SUCCESS(status))
        {
            KeAcquireSpinLock(&st->JournalLock, &irql);
            st->Journal.persisted++;
            KeReleaseSpinLock(&st->JournalLock, irql);
        }
        else
        {
            (VOID)InterlockedExchange(&st->JournalDirty, 1);
            if (urgent != 0)
                (VOID)InterlockedExchange(&st->JournalUrgent, 1);
        }
    }
    if (InterlockedExchange(&st->PersistPending, 0) != 0)
        AgxwG17SessionPersistJob(Adapter, st->PersistJob, st->PersistResult);
    (VOID)InterlockedExchange(&st->FlushOwner, 0);
}

_Use_decl_annotations_
VOID AgxwG17RenderFlushJournalDeferred(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedCompareExchange(&st->JournalUrgent, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->PersistPending, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->RefusalRecordPending, 0, 0) != 0)
    {
        AgxwG17RenderFlushJournal(Adapter);
    }
    else if (InterlockedCompareExchange(&st->JournalDirty, 0, 0) != 0 &&
             KeQueryInterruptTime() -
                 (ULONGLONG)InterlockedCompareExchange64(&st->JournalLastWrite, 0, 0) >=
                 10000000u)
    {
        if (InterlockedCompareExchange(&st->JournalWorkQueued, 1, 0) == 0)
            ExQueueWorkItem(&st->JournalWork, DelayedWorkQueue);
    }
}

static VOID AgxwG17rNoteNotify(AGXW_G17R_STATE *St, NTSTATUS Sync, BOOLEAN DpcCalled,
                               BOOLEAN Dpc, BOOLEAN Fault)
{
    KIRQL irql;

    KeAcquireSpinLock(&St->JournalLock, &irql);
    /* S5: the first callback result and every failure are written at once. */
    if (St->Journal.sync_first == AGXW_G17_DDI_STATUS_NONE || !NT_SUCCESS(Sync))
        (VOID)InterlockedExchange(&St->JournalUrgent, 1);
    if (St->Journal.sync_first == AGXW_G17_DDI_STATUS_NONE)
        St->Journal.sync_first = (int32_t)Sync;
    St->Journal.sync_last = (int32_t)Sync;
    if (NT_SUCCESS(Sync))
        St->Journal.sync_ok++;
    else
        St->Journal.sync_fail++;
    if (DpcCalled)
    {
        if (Dpc)
            St->Journal.dpc_true++;
        else
            St->Journal.dpc_false++;
    }
    if (NT_SUCCESS(Sync))
    {
        if (Fault)
            St->Journal.faults++;
        else
            St->Journal.notified++;
    }
    KeReleaseSpinLock(&St->JournalLock, irql);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
}

/* ---- Device-VM mapper callbacks (DeviceLock held) ----------------------------------- */

typedef struct _AGXW_G17R_MAPPER {
    struct agxw_kernel_uat_mapper Mapper; /* MUST remain offset 0 for Vm->Mapper */
    AGXW_G17R_STATE *State;
    HANDLE Process;
} AGXW_G17R_MAPPER;

_Static_assert(offsetof(AGXW_G17R_MAPPER, Mapper) == 0u,
               "AGXW_G17R_MAPPER.Mapper must be at offset 0");

static void AgxwG17rUatTlbi(void *Context);
static VOID AgxwG17rTableHashInsertLocked(AGXW_G17R_STATE *St, ULONG Index, uint64_t Physical);

static int32_t AgxwG17rUatAllocate(void *Context, uint32_t Level, struct agxw_kernel_uat_page *Out)
{
    AGXW_G17R_MAPPER *wrapper = (AGXW_G17R_MAPPER *)Context;
    AGXW_G17R_STATE *st = wrapper != NULL ? wrapper->State : NULL;
    uint64_t pa = 0;
    PUCHAR cpu = NULL;

    AGXW_UNUSED(Level);
    if (st == NULL || st->Tables == NULL || Out == NULL)
        return -1;
    if (st->TableFreeCount != 0u)
    {
        if (st->TableFreeTlbiNeeded)
        {
            if (st->Adapter == NULL ||
                InterlockedCompareExchange(&st->Adapter->G17GpuOff, 0, 0) == 0)
                AgxwG17rUatTlbi(Context);
            KeMemoryBarrier();
            st->TableFreeTlbiNeeded = FALSE;
        }
        for (ULONG i = 0; i < st->TableCount; i++)
        {
            if (!st->Tables[i].Free)
                continue;
            cpu = st->Tables[i].Cpu;
            pa = st->Tables[i].Physical;
            RtlZeroMemory(cpu, AGXW_G17R_PAGE);
            if (AgxwNeedsUatTableClean(st->Adapter))
                AgxwCleanDcachePoc((const VOID *)cpu, AGXW_G17R_PAGE);
            KeMemoryBarrier();
            st->Tables[i].Free = FALSE;
            st->Tables[i].OwnerProcess = wrapper->Process;
            st->Tables[i].Reachable = FALSE;
            st->TableFreeCount--;
            Out->physical_address = pa;
            Out->cpu_cookie = (uint64_t)(ULONG_PTR)cpu;
            Out->platform_cookie = pa;
            return 0;
        }
        st->TableFreeCount = 0u;
    }
    if (st->TableCount >= AGXW_G17R_TABLES)
        return -1;
    cpu = AgxwG17SessionAllocate(AGXW_G17R_PAGE, FALSE, &pa);
    if (cpu == NULL)
        return -1;
    st->Tables[st->TableCount].Physical = pa;
    st->Tables[st->TableCount].Cpu = cpu;
    st->Tables[st->TableCount].OwnerProcess = wrapper->Process;
    st->Tables[st->TableCount].Free = FALSE;
    st->Tables[st->TableCount].Reachable = FALSE;
    AgxwG17rTableHashInsertLocked(st, st->TableCount, pa);
    st->TableCount++;
    Out->physical_address = pa;
    Out->cpu_cookie = (uint64_t)(ULONG_PTR)cpu;
    Out->platform_cookie = pa;
    return 0;
}

static ULONG AgxwG17rTableHashSlot(uint64_t Physical)
{
    uint64_t p = Physical >> 14u;
    p ^= p >> 11u;
    p ^= p >> 21u;
    return (ULONG)(p & AGXW_G17R_TABLE_HASH_MASK);
}

static VOID AgxwG17rTableHashInsertLocked(AGXW_G17R_STATE *St, ULONG Index, uint64_t Physical)
{
    ULONG slot = AgxwG17rTableHashSlot(Physical);

    for (ULONG probe = 0u; probe < AGXW_G17R_TABLE_HASH_SIZE; probe++)
    {
        USHORT cur = St->TableHash[slot];
        if (cur == 0u || (ULONG)(cur - 1u) == Index)
        {
            St->TableHash[slot] = (USHORT)(Index + 1u);
            return;
        }
        slot = (slot + 1u) & AGXW_G17R_TABLE_HASH_MASK;
    }
}

static LONG AgxwG17rFindTableIndexLocked(const AGXW_G17R_STATE *St, uint64_t Physical)
{
    ULONG slot;

    if (St == NULL || St->Tables == NULL || St->TableCount == 0u || Physical == 0u)
        return -1;
    slot = AgxwG17rTableHashSlot(Physical);
    for (ULONG probe = 0u; probe < AGXW_G17R_TABLE_HASH_SIZE; probe++)
    {
        USHORT cur = St->TableHash[slot];
        if (cur == 0u)
            return -1;
        if ((ULONG)(cur - 1u) < St->TableCount && St->Tables[cur - 1u].Physical == Physical)
            return (LONG)(cur - 1u);
        slot = (slot + 1u) & AGXW_G17R_TABLE_HASH_MASK;
    }
    return -1;
}

/* Recycle unreachable/rolled-back tables into the internal free list (never
 * returning physical pages to Windows) and require TLBI + zero before reuse. */
static void AgxwG17rUatFree(void *Context, const struct agxw_kernel_uat_page *Page)
{
    AGXW_G17R_MAPPER *wrapper = (AGXW_G17R_MAPPER *)Context;
    AGXW_G17R_STATE *st = wrapper != NULL ? wrapper->State : NULL;
    LONG idx;

    if (st == NULL || st->Tables == NULL || Page == NULL || Page->physical_address == 0u)
        return;
    idx = AgxwG17rFindTableIndexLocked(st, Page->physical_address);
    if (idx >= 0 && !st->Tables[idx].Free && st->Tables[idx].OwnerProcess == wrapper->Process)
    {
        st->Tables[idx].Free = TRUE;
        st->Tables[idx].OwnerProcess = NULL;
        st->Tables[idx].Reachable = FALSE;
        st->TableFreeCount++;
        st->TableFreeTlbiNeeded = TRUE;
    }
}

static int32_t AgxwG17rUatRead(void *Context, const struct agxw_kernel_uat_page *Page,
                               uint32_t Offset, uint64_t *Value)
{
    AGXW_UNUSED(Context);
    if (Page == NULL || Value == NULL || Page->cpu_cookie == 0u ||
        Offset > AGXW_G17R_PAGE - 8u || (Offset & 7u) != 0u)
        return -1;
    *Value = *(volatile uint64_t *)((PUCHAR)(ULONG_PTR)Page->cpu_cookie + Offset);
    return 0;
}

static int32_t AgxwG17rUatWrite(void *Context, const struct agxw_kernel_uat_page *Page,
                                uint32_t Offset, uint64_t Value)
{
    AGXW_G17R_MAPPER *wrapper = (AGXW_G17R_MAPPER *)Context;
    AGXW_G17R_STATE *st = wrapper != NULL ? wrapper->State : NULL;
    volatile uint64_t *dst;
    if (Page == NULL || Page->cpu_cookie == 0u || Offset > AGXW_G17R_PAGE - 8u ||
        (Offset & 7u) != 0u)
        return -1;
    dst = (volatile uint64_t *)((PUCHAR)(ULONG_PTR)Page->cpu_cookie + Offset);
    *dst = Value;
    if (st != NULL && AgxwNeedsUatTableClean(st->Adapter))
        AgxwCleanDcachePoc((const VOID *)dst, sizeof(uint64_t));
    return 0;
}

static void AgxwG17rUatTlbi(void *Context)
{
    AGXW_G17R_MAPPER *wrapper = (AGXW_G17R_MAPPER *)Context;
    AGXW_G17R_STATE *st = wrapper != NULL ? wrapper->State : NULL;

    if (st != NULL && st->SharedContext != 0u)
        AgxwG17SessionTlbiAsid(st->SharedContext);
    else
        AgxwG17SessionTlbiAll();
}

/* VidMm's tables are reached through their retained hardware twins; tables
 * this file allocated through its own ledger. Nothing else is admitted. */
static int32_t AgxwG17rUatResolve(void *Context, uint64_t Physical, struct agxw_kernel_uat_page *Out)
{
    AGXW_G17R_MAPPER *wrapper = (AGXW_G17R_MAPPER *)Context;
    AGXW_G17R_STATE *st = wrapper != NULL ? wrapper->State : NULL;
    uint64_t cpu = 0;

    if (st == NULL || Out == NULL || (Physical & (AGXW_G17R_PAGE - 1u)) != 0u)
        return -1;
    if (!AgxwResolveGpuCpuPageLocked(st->Adapter, Physical, &cpu) || cpu == 0u)
    {
        LONG idx = AgxwG17rFindTableIndexLocked(st, Physical);
        cpu = 0;
        if (idx >= 0 && !st->Tables[idx].Free)
            cpu = (uint64_t)(ULONG_PTR)st->Tables[idx].Cpu;
        if (cpu == 0u && st->EmptyRootCpu != NULL && st->EmptyRoot == Physical)
            cpu = (uint64_t)(ULONG_PTR)st->EmptyRootCpu;
        for (ULONG v = 1; cpu == 0u && v < AGXW_G17R_SLOTS; v++)
        {
            if (st->Vm[v].EmptyRootCpu != NULL && st->Vm[v].EmptyRoot == Physical)
                cpu = (uint64_t)(ULONG_PTR)st->Vm[v].EmptyRootCpu;
        }
        if (cpu == 0u)
            return -1;
    }
    Out->physical_address = Physical;
    Out->cpu_cookie = cpu;
    Out->platform_cookie = Physical;
    return 0;
}

static VOID AgxwG17rMarkTableReachableLocked(AGXW_G17R_STATE *St, uint64_t Physical)
{
    LONG idx = AgxwG17rFindTableIndexLocked(St, Physical);

    if (idx >= 0 && !St->Tables[idx].Free)
        St->Tables[idx].Reachable = TRUE;
}

static uint64_t AgxwG17rResolveTableCpuLocked(AGXW_G17R_STATE *St, uint64_t Physical)
{
    uint64_t cpu = 0u;
    LONG idx;

    if (AgxwResolveGpuCpuPageLocked(St->Adapter, Physical, &cpu) && cpu != 0u)
        return cpu;
    idx = AgxwG17rFindTableIndexLocked(St, Physical);
    if (idx >= 0 && !St->Tables[idx].Free)
        return (uint64_t)(ULONG_PTR)St->Tables[idx].Cpu;
    return 0u;
}

/* Snapshot the exact root and mid PDEs covering every driver object (and its
 * guard pages) in Vm once ObjectsVerified is proven TRUE. All J813 driver VAs
 * lie in [AGXW_J813_DRIVER_START, AGXW_J813_DRIVER_END), which sits under
 * root[1] in the 42-bit 3-level 16 KiB UAT hierarchy (shift 36 -> 25 -> 14). */
static VOID AgxwG17rCaptureDriverPdesLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm)
{
    const struct agxw_g17_vm_object *objs;
    const uint64_t tableMask = NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    uint64_t rootCpu, rootPde, midPa, midCpu;
    uint32_t midCount = 0u;

    Vm->DriverPdeSnapValid = FALSE;
    Vm->DriverMidCount = 0u;
    if (St == NULL || Vm == NULL || !Vm->ObjectsVerified || Vm->Root == 0u ||
        Vm->ObjectCount == 0u)
        return;
    objs = St->SharedObjects != NULL ? St->SharedObjects : Vm->Objects;
    if (objs == NULL)
        return;
    rootCpu = AgxwG17rResolveTableCpuLocked(St, Vm->Root);
    if (rootCpu == 0u)
        return;
    rootPde = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)rootCpu +
                                           (SIZE_T)1u * sizeof(uint64_t));
    if ((rootPde & tableMask) != tableMask)
        return;
    midPa = rootPde & NTASI_AGX_UAT_OFFSET_MASK;
    midCpu = AgxwG17rResolveTableCpuLocked(St, midPa);
    if (midCpu == 0u)
        return;
    for (uint32_t i = 0u; i < Vm->ObjectCount; i++)
    {
        uint64_t lo = objs[i].va >= AGXW_G17R_PAGE ? objs[i].va - AGXW_G17R_PAGE : 0u;
        uint64_t hi = objs[i].va + (uint64_t)objs[i].pages * AGXW_G17R_PAGE + AGXW_G17R_PAGE;
        uint32_t firstMid, lastMid;

        if ((lo >> 36u) != 1u || ((hi - 1u) >> 36u) != 1u)
            return;
        firstMid = (uint32_t)((lo >> 25u) & 0x7ffu);
        lastMid = (uint32_t)(((hi - 1u) >> 25u) & 0x7ffu);
        for (uint32_t m = firstMid; m <= lastMid; m++)
        {
            BOOLEAN seen = FALSE;
            for (uint32_t k = 0u; k < midCount; k++)
            {
                if (Vm->DriverMidIdx[k] == (uint16_t)m)
                {
                    seen = TRUE;
                    break;
                }
            }
            if (seen)
                continue;
            if (midCount >= RTL_NUMBER_OF(Vm->DriverMidIdx))
                return;
            Vm->DriverMidIdx[midCount] = (uint16_t)m;
            Vm->DriverMidPde[midCount] =
                *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)midCpu +
                                             (SIZE_T)m * sizeof(uint64_t));
            midCount++;
        }
    }
    if (midCount == 0u)
        return;
    Vm->DriverRootPa = Vm->Root;
    Vm->DriverRootPde = rootPde;
    Vm->DriverMidCount = midCount;
    Vm->DriverPdeSnapValid = TRUE;
}

static BOOLEAN AgxwG17rDriverPdesIntactLocked(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm)
{
    const uint64_t tableMask = NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    uint64_t rootCpu, rootPde, midPa, midCpu;

    if (St == NULL || Vm == NULL || !Vm->ObjectsVerified || !Vm->DriverPdeSnapValid ||
        Vm->DriverMidCount == 0u || Vm->Root == 0u || Vm->Root != Vm->DriverRootPa)
        return FALSE;
    rootCpu = AgxwG17rResolveTableCpuLocked(St, Vm->Root);
    if (rootCpu == 0u)
        return FALSE;
    rootPde = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)rootCpu +
                                           (SIZE_T)1u * sizeof(uint64_t));
    if (rootPde != Vm->DriverRootPde || (rootPde & tableMask) != tableMask)
        return FALSE;
    midPa = rootPde & NTASI_AGX_UAT_OFFSET_MASK;
    midCpu = AgxwG17rResolveTableCpuLocked(St, midPa);
    if (midCpu == 0u)
        return FALSE;
    for (uint32_t k = 0u; k < Vm->DriverMidCount; k++)
    {
        uint64_t cur = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)midCpu +
                                                    (SIZE_T)Vm->DriverMidIdx[k] * sizeof(uint64_t));
        if (cur != Vm->DriverMidPde[k])
            return FALSE;
    }
    return TRUE;
}

/* Reclaim orphaned UAT tables belonging to Process whose creating VM/mapper
 * was already destroyed (e.g. repeated CreateDevice/DestroyDevice churn in one
 * process). Must be called under DeviceLock outside any active UAT transaction. */
static VOID AgxwG17rReclaimOrphanedTablesForProcessLocked(AGXW_G17R_STATE *St, HANDLE Process)
{
    const ULONG entriesPerPage = AGXW_G17R_PAGE / (ULONG)sizeof(uint64_t);
    const uint64_t tableMask = NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    BOOLEAN foundRoot = FALSE;

    if (St == NULL || St->Tables == NULL || Process == NULL ||
        InterlockedCompareExchange(&St->Lost, 0, 0) != 0)
        return;
    if (St->InflightSlot != 0u && St->InflightSlot < AGXW_G17R_SLOTS &&
        St->Vm[St->InflightSlot].Process == Process)
        return;
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        const AGXW_G17R_VM *vm = &St->Vm[v];
        if ((!vm->Assigned && !vm->Retained) || vm->Process != Process)
            continue;
        if (vm->Inflight || vm->PendingCount != 0u || vm->JobBroken || vm->Stale)
            return;
        if (vm->Published)
        {
            uint64_t rootCpu = 0u;
            if (vm->Root == 0u || !AgxwResolveGpuCpuPageLocked(St->Adapter, vm->Root, &rootCpu) ||
                rootCpu == 0u)
                return;
            foundRoot = TRUE;
        }
    }
    if (!foundRoot)
        return;
    for (ULONG i = 0u; i < St->TableCount; i++)
        St->Tables[i].Reachable = FALSE;
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        const AGXW_G17R_VM *vm = &St->Vm[v];
        uint64_t rootCpu = 0u;
        BOOLEAN duplicate = FALSE;

        if ((!vm->Assigned && !vm->Retained) || vm->Process != Process)
            continue;
        /* Keep tables still tracked as owned by a live mapper (that mapper will
         * release them via AgxwG17rUatFree on reconcile). */
        if (vm->Mapper != NULL)
        {
            for (uint32_t t = 0u; t < AGXW_KERNEL_UAT_MAX_TABLES; t++)
            {
                if (vm->Mapper->tables[t].in_use != 0u && vm->Mapper->tables[t].owned != 0u)
                    AgxwG17rMarkTableReachableLocked(St, vm->Mapper->tables[t].page.physical_address);
            }
        }
        if (!vm->Published || vm->Root == 0u)
            continue;
        for (ULONG prev = 1u; prev < v; prev++)
        {
            if ((St->Vm[prev].Assigned || St->Vm[prev].Retained) &&
                St->Vm[prev].Process == Process && St->Vm[prev].Published &&
                St->Vm[prev].Root == vm->Root)
            {
                duplicate = TRUE;
                break;
            }
        }
        if (duplicate)
            continue;
        if (!AgxwResolveGpuCpuPageLocked(St->Adapter, vm->Root, &rootCpu) || rootCpu == 0u)
            return;
        for (ULONG e1 = 0u; e1 < entriesPerPage; e1++)
        {
            uint64_t desc1 = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)rootCpu +
                                                          (SIZE_T)e1 * sizeof(uint64_t));
            uint64_t l2Pa;
            uint64_t l2Cpu;

            if ((desc1 & tableMask) != tableMask)
                continue;
            l2Pa = desc1 & NTASI_AGX_UAT_OFFSET_MASK;
            AgxwG17rMarkTableReachableLocked(St, l2Pa);
            l2Cpu = AgxwG17rResolveTableCpuLocked(St, l2Pa);
            if (l2Cpu == 0u)
                return; /* fail closed: never reclaim if any L2 branch cannot be walked */
            for (ULONG e2 = 0u; e2 < entriesPerPage; e2++)
            {
                uint64_t desc2 = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)l2Cpu +
                                                              (SIZE_T)e2 * sizeof(uint64_t));
                if ((desc2 & tableMask) != tableMask)
                    continue;
                AgxwG17rMarkTableReachableLocked(St, desc2 & NTASI_AGX_UAT_OFFSET_MASK);
            }
        }
    }
    for (ULONG i = 0u; i < St->TableCount; i++)
    {
        if (!St->Tables[i].Free && St->Tables[i].OwnerProcess == Process && !St->Tables[i].Reachable)
        {
            St->Tables[i].Free = TRUE;
            St->Tables[i].OwnerProcess = NULL;
            St->TableFreeCount++;
            St->TableFreeTlbiNeeded = TRUE;
        }
    }
}

static VOID AgxwG17rFreeVmMapperLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm)
{
    if (Vm == NULL || Vm->Mapper == NULL)
        return;
    if (St != NULL && St->SharedJob != NULL && St->SharedJob->vm == Vm->Mapper)
    {
        St->SharedJob->vm = NULL;
        St->SharedJob->prepared_valid = 0u;
        St->SharedJob->prepared_pipelined = 0u;
        St->SharedJob->prepared_vm = NULL;
    }
    ExFreePoolWithTag(Vm->Mapper, AGXW_G17R_TAG);
    Vm->Mapper = NULL;
}

/* ---- VM backend (CreateDevice / DestroyDevice, DeviceLock held) --------------------- */

static int AgxwG17rServiceSlotLocked(AGXW_G17R_STATE *St, ULONG Slot, BOOLEAN DeferCrossVmDrain);
static int AgxwG17rServiceActiveLocked(AGXW_G17R_STATE *St, BOOLEAN DeferCrossVmDrain);
static VOID AgxwG17rHaltLocked(AGXW_G17R_STATE *St, LONG Result, ULONG Tag);
static VOID AgxwG17rDropOutstanding(AGXW_G17R_STATE *St);
static VOID AgxwG17rSyncOutstanding(AGXW_G17R_STATE *St);
static VOID AgxwG17rLose(AGXW_G17R_STATE *St, struct agxw_g17_job *Job, LONG Result);
static BOOLEAN AgxwG17rTakeTimeoutLocked(AGXW_G17R_STATE *St);
static int AgxwG17rRetractActiveLocked(AGXW_G17R_STATE *St, USHORT Ddi, ULONG Where);
static int AgxwG17rPublishActiveLocked(AGXW_G17R_STATE *St, ULONG Slot, USHORT Ddi, ULONG Where);
static VOID AgxwG17rParkSharedJobLocked(AGXW_G17R_STATE *St, ULONG FromSlot);
static NTSTATUS AgxwG17rHandOffToVmLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                          USHORT Ddi, ULONG ContextId, BOOLEAN *Lost);

/* Microseconds since `Start` on the performance counter. The interrupt-time
 * clock moves in timer ticks (boot 102's hand-offs read 16856 and 0 us). */
static uint64_t AgxwG17rElapsedUs(LARGE_INTEGER Start, LARGE_INTEGER Frequency)
{
    LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

    if (Frequency.QuadPart <= 0 || end.QuadPart <= Start.QuadPart)
        return 0;
    return (uint64_t)(end.QuadPart - Start.QuadPart) * 1000000u / (uint64_t)Frequency.QuadPart;
}

/* A12: which device holds the job, in which hand-off mode, and the
 * generations it retired (BINDING; decode-ddi-journal.py reason 37). */
static VOID AgxwG17rRecordBinding(AGXW_G17R_STATE *St, USHORT Ddi, const AGXW_G17R_VM *Vm, ULONG Where)
{
    uint32_t generation, used;

    if (Vm->Job == NULL || Vm->Ordinal == 0u)
        return;
    generation = Vm->Job->generation;
    used = generation >= Vm->FirstGeneration ? generation - Vm->FirstGeneration : 0u;
    AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_BINDING, STATUS_SUCCESS, Where,
                   ((ULONGLONG)(Vm->Ordinal & 0xffffu) << 48) |
                       ((ULONGLONG)(agxw_g17_job_scrub_enforced(Vm->Job)
                                        ? AGXW_G17_BINDING_SCRUB_ENFORCED
                                        : AGXW_G17_BINDING_UNSAFE_NO_SCRUB)
                        << 40) |
                       ((ULONGLONG)(used & 0xfffffu) << 20) | (generation & 0xfffffu));
}

/* Item 50 (H1, H2, H5, H10), DeviceLock held: retract the currently published
 * client VM from hardware TTBAT[SharedContext] by writing (EmptyRoot, EmptyRoot)
 * and issuing TLBI ASIDE1OS(SharedContext). Must be called only when no work
 * is in flight (or after a fault/stop). */

/* The upper-half TTBR a user context gets. J715 (G16G, 25G83): none (ttb1 = 0), the
 * configuration agx16 proved on the M4; the other chips: the per-adapter empty root. */
static uint64_t AgxwG17rTtb1(const AGXW_G17R_STATE *St, uint64_t EmptyRoot, uint32_t Ctx)
{
    if (St != NULL && St->Boot != NULL && St->Boot->config.g16 != NULL)
        return 0u;
    return EmptyRoot | 1u | ((uint64_t)Ctx << 48);
}
static int AgxwG17rRetractActiveLocked(AGXW_G17R_STATE *St, USHORT Ddi, ULONG Where)
{
    uint32_t ctx;
    uint64_t empty;
    int result;

    if (St == NULL || St->ActiveSlot == 0u)
        return 0;
    /* A GPU that is off walks no TTBAT. J715's GPU-off stops the firmware but leaves the GFX
     * domain powered, so there the context is still pointed away (and its TLB flushed). */
    if (St->Adapter != NULL && (St->Boot == NULL || St->Boot->config.g16 == NULL) &&
        InterlockedCompareExchange(&St->Adapter->G17GpuOff, 0, 0) != 0)
    {
        St->ActiveSlot = 0u;
        St->ActiveRoot = 0u;
        return 0;
    }
    ctx = St->SharedContext != 0u ? St->SharedContext : St->Vm[St->ActiveSlot].Context;
    if (ctx == 0u || St->EmptyRootCpu == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    empty = St->EmptyRoot | 1u | ((uint64_t)ctx << 48);
    result = agxw_g17_boot_redirect_context(St->Boot, ctx, empty,
                                            AgxwG17rTtb1(St, St->EmptyRoot, ctx));
    if (result != 0)
    {
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PUBLISH_FAILED, result, Where, empty);
        return result;
    }
    St->TtbatPublished = TRUE;
    St->ActiveSlot = 0u;
    St->ActiveRoot = 0u;
    return 0;
}

/* Item 50 (H1, H2), DeviceLock held: publish Slot's recorded root into
 * hardware TTBAT[SharedContext] under the firmware handoff lock and issue
 * TLBI ASIDE1OS(SharedContext). */
static int AgxwG17rPublishActiveLocked(AGXW_G17R_STATE *St, ULONG Slot, USHORT Ddi, ULONG Where)
{
    AGXW_G17R_VM *vm;
    uint64_t readback[2] = {0, 0};
    int result;

    if (St == NULL || Slot == 0u || Slot >= AGXW_VM_CONTEXT_COUNT)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    vm = &St->Vm[Slot];
    if (!vm->Assigned || !vm->Published || vm->Context == 0u)
        return AGXW_G17_BOOT_ERR_STATE;
    if (St->ActiveSlot == Slot && St->ActiveRoot == vm->Root)
        return 0;
    result = St->TtbatPublished
                 ? agxw_g17_boot_replace_context(St->Boot, vm->Context, vm->Ttb[0], vm->Ttb[1])
                 : agxw_g17_boot_publish_context(St->Boot, vm->Context, vm->Ttb[0], vm->Ttb[1]);
    if (result != 0)
    {
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PUBLISH_FAILED, result, Where, vm->Ttb[0]);
        return result;
    }
    St->TtbatPublished = TRUE;
    (VOID)agxw_g17_boot_read_context(St->Boot, vm->Context, readback);
    if (readback[0] != vm->Ttb[0] || readback[1] != vm->Ttb[1])
    {
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PUBLISH_FAILED, AGXW_G17_BOOT_ERR_ROOTS, Where,
                       readback[0]);
        return AGXW_G17_BOOT_ERR_ROOTS;
    }
    St->ActiveSlot = Slot;
    St->ActiveRoot = vm->Root;
    vm->LastTlbFlushSeq = St->PteChangeSeqGen;
    return 0;
}

/* Item 50, DeviceLock held: detach the shared job from a live VM (for example
 * at DestroyDevice or idle root move) and park its pointer on the single
 * retained slot AGXW_VM_CONTEXT_COUNT so AgxwG17RenderCpuAccessReadyLocked
 * continues checking agxw_g17_job_retirement_proven(SharedJob). */
static VOID AgxwG17rParkSharedJobLocked(AGXW_G17R_STATE *St, ULONG FromSlot)
{
    AGXW_G17R_VM *park;

    if (St == NULL || St->SharedJob == NULL)
        return;
    if (FromSlot != 0u && FromSlot < AGXW_VM_CONTEXT_COUNT && St->Vm[FromSlot].Job == St->SharedJob)
        St->Vm[FromSlot].Job = NULL;
    if (St->SharedJobOwner == FromSlot)
        St->SharedJobOwner = 0u;
    if (St->SharedJobOwner == 0u)
    {
        park = &St->Vm[AGXW_VM_CONTEXT_COUNT];
        park->Retained = TRUE;
        park->Context = St->SharedContext;
        park->Job = St->SharedJob;
        park->EmptyRoot = St->EmptyRoot;
        park->EmptyRootCpu = St->EmptyRootCpu;
    }
}

static int32_t AgxwG17rVmCreate(void *Context, uint32_t VmId,
                                const struct agxw_vm_description *Description)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    AGXW_G17R_STATE *st = AgxwG17rState(adapter);
    AGXW_G17R_VM *vm;
    uint32_t ctx;

    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT || Description == NULL)
        return -1;
    vm = &st->Vm[VmId];
    if (vm->Assigned)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_ARGUMENT,
                       STATUS_INVALID_DEVICE_STATE, AGXW_G17R_WHERE(VmId, vm->Context, 0), 0);
        return -2;
    }
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR, AGXW_G17R_WHERE(VmId, 0, 0), 0);
        return -3;
    }
    /* Item 50 (lifts Boot 2 R1 & R2): every client VM shares the single user
     * TTBAT context slot (slot 5) and one shared job handed off per submit via
     * native TLBI ASIDE1OS. No TTBAT slot exhaustion under process churn. */
    if (st->SharedContext == 0u)
        st->SharedContext = AGXW_VM_G17_FIRST_CONTEXT;
    ctx = st->SharedContext;
    if (st->EmptyRootCpu == NULL)
    {
        st->EmptyRootCpu = AgxwG17SessionAllocate(AGXW_G17R_PAGE, FALSE, &st->EmptyRoot);
        if (st->EmptyRootCpu == NULL)
        {
            AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_ALLOCATION,
                           STATUS_INSUFFICIENT_RESOURCES, AGXW_G17R_WHERE(VmId, ctx, 0), 0);
            return -5;
        }
    }
    RtlZeroMemory(vm, sizeof(*vm));
    vm->EmptyRoot = st->EmptyRoot;
    vm->EmptyRootCpu = st->EmptyRootCpu;
    vm->Context = ctx;
    vm->Process = (HANDLE)(ULONG_PTR)Description->process_cookie;
    vm->Assigned = TRUE;
    st->ContextsBusy |= UINT64_C(1) << ctx;
    AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                   AGXW_G17R_WHERE(VmId, ctx, 0), Description->pasid);
    return 0;
}

/* Fix 3 + Item 50: service the shared job (whichever VM is currently in flight
 * or ahead in the global FIFO pending queue) until Slot has no work in flight
 * or queued, or the bound runs out. DeviceLock held. */
static BOOLEAN AgxwG17rWaitIdleLocked(AGXW_G17R_STATE *St, ULONG Slot, ULONG Ms)
{
    AGXW_G17R_VM *vm = &St->Vm[Slot];
    ULONGLONG start = KeQueryInterruptTime();
    LARGE_INTEGER step;

    step.QuadPart = -10000; /* 1 ms */
    for (;;)
    {
        if (!vm->Inflight && vm->PendingCount == 0u)
            return TRUE;
        /* N6 F110: a reset since the last poll owns the slot. Consume it
         * here, as the poll would, rather than retire or publish anything
         * after dxgkrnl's ResetFromTimeout. */
        if (AgxwG17rTakeTimeoutLocked(St) || InterlockedCompareExchange(&St->Lost, 0, 0) != 0 ||
            (St->SharedJob == NULL && vm->Job == NULL) ||
            AgxwG17rServiceActiveLocked(St, FALSE) < 0)
            return FALSE;
        if (!vm->Inflight && vm->PendingCount == 0u)
        {
            (VOID)AgxwCompletionWakeFromG17Irq(St->Adapter);
            return TRUE;
        }
        if (KeQueryInterruptTime() - start >= (ULONGLONG)Ms * 10000u ||
            KeGetCurrentIrql() != PASSIVE_LEVEL)
            return FALSE;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &step);
    }
}

static int32_t AgxwG17rVmDestroy(void *Context, uint32_t VmId,
                                 const struct agxw_vm_description *Description)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    AGXW_G17R_STATE *st = AgxwG17rState(adapter);
    AGXW_G17R_VM *vm;
    BOOLEAN idle;
    uint32_t ctx;
    ULONG where;
    int result = 0;

    AGXW_UNUSED(Description);
    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT)
        return -1;
    vm = &st->Vm[VmId];
    if (!vm->Assigned)
        return 0;
    ctx = vm->Context;
    where = AGXW_G17R_WHERE(VmId, ctx, 0);
    /* Fix 3 + Item 50 H10: never return while the GPU may still use VidMm's root. */
    idle = AgxwG17rWaitIdleLocked(st, VmId, AGXW_G17R_DESTROY_WAIT_MS);
    AgxwG17rRecordBinding(st, AGXW_G17_DDI_DESTROY_DEVICE, vm, where);
    if (!idle)
    {
        struct agxw_vm_g17_fence *f =
            vm->Inflight ? agxw_vm_g17_fence_find(&st->Fences, vm->InflightFence, VmId) : NULL;

        AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_DEVICE, AGXW_G17_REASON_DESTROY_BUSY,
                       STATUS_DEVICE_BUSY, where,
                       ((ULONGLONG)vm->PendingCount << 32) | vm->InflightFence);
        if (f != NULL)
            f->state = AGXW_VM_G17_FENCE_FAULTED; /* reported: the adapter is lost */
        if (st->Boot->running && !st->Boot->faulted)
            agxw_g17_boot_fault(st->Boot, AGXW_G17_JOB_ERR_TIMEOUT, 0x44535452u /* 'DSTR' */);
        AgxwG17rLose(st, st->SharedJob != NULL ? st->SharedJob : vm->Job, AGXW_G17_JOB_ERR_TIMEOUT);
        AgxwG17rDropOutstanding(st);
        if (st->ActiveSlot == VmId)
            (VOID)AgxwG17rRetractActiveLocked(st, AGXW_G17_DDI_DESTROY_DEVICE, where);
        if (st->SharedJobOwner == VmId)
            AgxwG17rParkSharedJobLocked(st, VmId);
        if (agxw_vm_g17_fence_live(&st->Fences, VmId) != 0u)
        {
            (VOID)agxw_vm_g17_fence_relocate(&st->Fences, VmId, AGXW_VM_CONTEXT_COUNT);
            AgxwG17rSyncOutstanding(st);
        }
        RtlZeroMemory(vm, sizeof(*vm));
        return 0;
    }
    /* Item 50 H10: if this VM is currently published in hardware TTBAT,
     * retract to the shared empty root and issue TLBI ASIDE1OS(ctx) before
     * returning so VidMm may safely reclaim this VM's root page. */
    if (st->ActiveSlot == VmId)
    {
        result = AgxwG17rRetractActiveLocked(st, AGXW_G17_DDI_DESTROY_DEVICE, where);
        if (result == 0)
        {
            vm->Redirected = TRUE;
            AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_DEVICE, AGXW_G17_REASON_REDIRECTED,
                           STATUS_SUCCESS, where,
                           st->EmptyRoot | 1u | ((uint64_t)ctx << 48));
        }
        else
        {
            /* Cannot point TTBAT away from a root VidMm is about to free:
             * fail closed with confirmed GPU off (H8). */
            if (st->Boot->running && !st->Boot->faulted)
                agxw_g17_boot_fault(st->Boot, result, 0x44535452u /* 'DSTR' */);
            AgxwG17rLose(st, st->SharedJob != NULL ? st->SharedJob : vm->Job, result);
            AgxwG17rDropOutstanding(st);
        }
    }
    if (st->SharedJobOwner == VmId)
        AgxwG17rParkSharedJobLocked(st, VmId);
    if (result == 0)
        AgxwG17rFreeVmMapperLocked(st, vm);
    /* Preserve any RETIRED fences awaiting lock-free notify in the poll worker. */
    if (agxw_vm_g17_fence_live(&st->Fences, VmId) != 0u)
    {
        (VOID)agxw_vm_g17_fence_relocate(&st->Fences, VmId, AGXW_VM_CONTEXT_COUNT);
        AgxwG17rSyncOutstanding(st);
    }
    AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_DEVICE, AGXW_G17_REASON_OK, STATUS_SUCCESS, where, 0);
    RtlZeroMemory(vm, sizeof(*vm));
    return 0;
}

/* ---- Context backend: no firmware queue until the first submit --------------------- */

static int32_t AgxwG17rQueueCreate(void *Context, uint32_t ContextId,
                                   const struct agxw_context_description *Description,
                                   uint64_t *Cookie)
{
    AGXW_G17R_STATE *st = AgxwG17rState((PAGXW_ADAPTER)Context);

    if (st == NULL || Description == NULL || Cookie == NULL || ContextId == 0u)
        return -1;
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_CONTEXT, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR,
                       AGXW_G17R_WHERE(Description->vm_id, 0, ContextId), 0);
        return -2;
    }
    *Cookie = ContextId;
    AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_CONTEXT, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                   AGXW_G17R_WHERE(Description->vm_id,
                                   Description->vm_id < AGXW_VM_CONTEXT_COUNT
                                       ? st->Vm[Description->vm_id].Context
                                       : 0u,
                                   ContextId),
                   Description->priority);
    return 0;
}

/* The job session belongs to the VM, not to this context: nothing to undo. */
static int32_t AgxwG17rQueueDestroy(void *Context, uint32_t ContextId, uint64_t Cookie,
                                    const struct agxw_context_description *Description)
{
    AGXW_G17R_STATE *st = AgxwG17rState((PAGXW_ADAPTER)Context);

    AGXW_UNUSED(Cookie);
    if (st != NULL && Description != NULL)
        AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_CONTEXT, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                       AGXW_G17R_WHERE(Description->vm_id, 0, ContextId), 0);
    return 0;
}

/* ---- Start -------------------------------------------------------------------------- */

/* The memory model's rule (MEMORY-MODEL.md): the GPU walks no system
 * process's tables. It rests on the job open's reservation check
 * (RequireReservation: a job opens only for a process whose driver-range
 * reservation succeeded, and system processes never get one, Process.c), and
 * the operator's AgxwReserveVa=0 would turn that check off. Any G17 start
 * on the J813 (unified or render-only: both can open a job) refuses a present
 * 0, closed: journalled as START RESERVATION, status
 * AGXW_G17_RESERVE_VA_OFF_REFUSED, where 0, detail 0 (the value), the check
 * left on. Absent (or not a DWORD) or nonzero: the check on. The legacy
 * backend never reads it. PASSIVE, no lock held; St is published and its
 * journal is live. */
static NTSTATUS AgxwG17rStartReserveVa(AGXW_G17R_STATE *St, DEVICE_OBJECT *DriverKeyDevice)
{
    ULONG value = 1u;

    St->RequireReservation = TRUE;
    if (!AgxwReadDriverKeyDword(DriverKeyDevice, L"AgxwReserveVa", &value) || value != 0u)
        return STATUS_SUCCESS;
    if (AgxwUsesAgx3Backend(St->Adapter) &&
        agxw_profile_is_42bit(AgxwHardwareProfile(St->Adapter)))
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_START, AGXW_G17_REASON_RESERVATION,
                       AGXW_G17_RESERVE_VA_OFF_REFUSED, 0, 0);
        return AGXW_G17_RESERVE_VA_OFF_REFUSED;
    }
    /* Operator opt-out only: then the paging guard and the per-submit object
     * check are the sole protection of the driver range. */
    St->RequireReservation = FALSE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwG17RenderInitialize(PAGXW_ADAPTER Adapter)
{
    PVOID *slot = AgxwG17SessionRenderSlot(Adapter);
    struct agxw_g17_boot *boot = AgxwG17SessionBoot(Adapter);
    AGXW_G17R_STATE *st;
    uint32_t bits;
    NTSTATUS status;

    if (Adapter == NULL || slot == NULL || *slot != NULL || boot == NULL || !boot->running ||
        boot->faulted || AgxwG17SessionGfxData(Adapter) == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    bits = agxw_profile_root_index_bits(AgxwHardwareProfile(Adapter));
    if (bits == 0u || agxw_paging_set_root_index_bits(bits) != 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    st = (AGXW_G17R_STATE *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*st), AGXW_G17R_TAG);
    if (st == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    st->Magic = AGXW_G17R_MAGIC;
    st->Adapter = Adapter;
    st->Boot = boot;
    st->GfxData = AgxwG17SessionGfxData(Adapter);
    if (!AgxwG17SessionJobOps(Adapter, &st->JobOps))
    {
        ExFreePoolWithTag(st, AGXW_G17R_TAG); /* not yet reachable */
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* 0.19.20.0: the compute stream-word check reads client memory (N2). */
    st->JobOps.read_physical = AgxwG17rReadPhysical;
    st->LastTib = AGXW_G17R_TIB_NONE;
    st->IdleServiceMs = 16u;
    st->TaInlineMaxUs = 80u;
    st->TaThreadPollMaxUs = 300u;
    st->BoostEffort = AGXW_G17_EFFORT_MAX;
    st->IdleEffortHoldMs = 1000u;
    st->ThermalEffortCap = (LONG)AGXW_G17_EFFORT_MAX;
    st->RequireReservation = TRUE;
    /* J715 (G16G): context 6, the first client context of agx16kmd's hardware-proven setup;
     * agx16 keeps its own client context 5 (the boot's carrier job). */
    st->SharedContext = boot->config.g16 != NULL ? 6u : AGXW_VM_G17_FIRST_CONTEXT;
    st->Tables = (AGXW_G17R_TABLE *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)AGXW_G17R_TABLES * sizeof(AGXW_G17R_TABLE),
        AGXW_G17R_TAG);
    st->UmaCpuBuckets = (AGXW_G17_UMA_SLAB **)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)AGXW_G17R_UMA_BUCKETS * sizeof(AGXW_G17_UMA_SLAB *),
        AGXW_G17R_UMA_TAG);
    st->UmaSharedBuckets = (AGXW_G17_UMA_SLAB **)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)AGXW_G17R_UMA_BUCKETS * sizeof(AGXW_G17_UMA_SLAB *),
        AGXW_G17R_UMA_TAG);
    if (st->Tables == NULL || st->UmaCpuBuckets == NULL || st->UmaSharedBuckets == NULL)
    {
        if (st->Tables != NULL)
            ExFreePoolWithTag(st->Tables, AGXW_G17R_TAG);
        if (st->UmaCpuBuckets != NULL)
            ExFreePoolWithTag(st->UmaCpuBuckets, AGXW_G17R_UMA_TAG);
        if (st->UmaSharedBuckets != NULL)
            ExFreePoolWithTag(st->UmaSharedBuckets, AGXW_G17R_UMA_TAG);
        ExFreePoolWithTag(st, AGXW_G17R_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    {
        ULONG value = 0;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwIdleServiceMs",
                                   &value))
            st->IdleServiceMs = value > 1000u ? 1000u : value;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwTaInlineUs",
                                   &value))
            st->TaInlineMaxUs = value > 1000u ? 1000u : value;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwTaPollMaxUs",
                                   &value))
            st->TaThreadPollMaxUs = value > 10000u ? 10000u : value;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwBoostEffortOverride", &value))
            st->BoostEffort = value > AGXW_G17_EFFORT_MAX ? AGXW_G17_EFFORT_MAX : value;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwIdleEffortMs", &value))
            st->IdleEffortHoldMs = value > 1000u ? 1000u : value;
        /* AgxwReserveVa is read once the journal can record a refusal
         * (AgxwG17rStartReserveVa, below). */
        /* 0.19.18.0 L2: refused command bytes are persisted only on opt-in. */
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                   AGXW_G17_REFUSAL_PAYLOAD_VALUE_NAME, &value))
            st->PersistRefusedPayload = value != 0u;
#ifdef AGXW_G17_BRINGUP_UNSAFE_HANDOFF
        /* A12, bring-up builds only: 0.19.12.0's hand-off (no scrub). Any
         * other build never reads it, and the job core ignores the flag. */
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwHandoffUnsafeNoScrub",
                                   &value) &&
            value != 0u)
            st->JobOps.flags |= AGXW_G17_JOB_UNSAFE_NO_SCRUB;
#endif
    }
    KeInitializeSpinLock(&st->JournalLock);
    KeInitializeEvent(&st->WorkRetiredEvent, NotificationEvent, TRUE);
    agxw_g17_ddi_journal_init(&st->Journal);
    st->Journal.root_bits = bits;
    /* P5: AgxwRefusalCount = 0 at the start's flush; a record beside a
     * zero count is an earlier boot's. */
    agxw_g17_refusal_ledger_init(&st->Refusals);
    st->RefusalCountPending = 1;
    ExInitializeWorkItem(&st->JournalWork, AgxwG17rJournalWorker, st);
    if (AgxwDriverObject != NULL)
        st->SmcPollWorkItem = IoAllocateWorkItem((PDEVICE_OBJECT)AgxwDriverObject);
    else if (Adapter->PhysicalDeviceObject != NULL)
        st->SmcPollWorkItem = IoAllocateWorkItem(Adapter->PhysicalDeviceObject);
    KeMemoryBarrier();
    *slot = st; /* retained until reboot, like the session */

    status = AgxwG17rStartReserveVa(st, Adapter->PhysicalDeviceObject);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwG17InitializeAllocationState(Adapter);
    if (!NT_SUCCESS(status))
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_START, AGXW_G17_REASON_ALLOCATION, status, 0, bits);
        return status;
    }
    /* No G14 stage ran in this mode: these backends replace nothing live. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    RtlZeroMemory(&Adapter->VmBackend, sizeof(Adapter->VmBackend));
    Adapter->VmBackend.context = Adapter;
    Adapter->VmBackend.create_context = AgxwG17rVmCreate;
    Adapter->VmBackend.destroy_context = AgxwG17rVmDestroy;
    RtlZeroMemory(&Adapter->ContextBackend, sizeof(Adapter->ContextBackend));
    RtlZeroMemory(&Adapter->ContextInfoTemplate, sizeof(Adapter->ContextInfoTemplate));
    Adapter->ContextBackend.context = Adapter;
    Adapter->ContextBackend.create_queue = AgxwG17rQueueCreate;
    Adapter->ContextBackend.destroy_queue = AgxwG17rQueueDestroy;
    /* The G14 template's limits, so the shared argument checks are unchanged. */
    Adapter->ContextInfoTemplate.DmaBufferSize =
        AGXW_MAX_CMDBUF_BYTES + (UINT)sizeof(struct agxw_dma_header);
    Adapter->ContextInfoTemplate.DmaBufferSegmentSet = AGXW_APERTURE_SEGMENT_SET;
    Adapter->ContextInfoTemplate.DmaBufferPrivateDataSize =
        (UINT)sizeof(struct agxw_submit_private_v4) +
        2u * AGXW_MAX_READ_RANGES_PER_SUBMIT * (UINT)sizeof(struct agxw_submit_read_range) +
        AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT *
            (UINT)sizeof(struct agxw_submit_fence_dependency) +
        AGXW_MAX_SYNCS_PER_SUBMIT * (UINT)sizeof(struct agxw_sync);
    Adapter->ContextInfoTemplate.Caps.NoPatchingRequired = 1u;
    Adapter->ContextInfoTemplate.PagingCompanionNodeId = AGXW_NODE_3D;
    Adapter->ContextBackendInstalled = TRUE;
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    /* Proof that persistence works at all (D1): written synchronously.
     * 0.19.18.0: bit 63 = AgxwPersistRefusedPayload was set (L2). */
    AgxwG17rRecord(st, AGXW_G17_DDI_START, AGXW_G17_REASON_OK, STATUS_SUCCESS, 0,
                   bits | ((ULONGLONG)st->IdleServiceMs << 16) |
                       ((ULONGLONG)st->JobOps.split_delay_us << 32) |
                       (st->PersistRefusedPayload ? AGXW_G17_DDI_START_REFUSED_PAYLOAD : 0u));
    (VOID)InterlockedExchange(&st->JournalUrgent, 1);
    AgxwG17RenderFlushJournal(Adapter);
    AgxwG17rQueueSmcThermal(st);
    return STATUS_SUCCESS;
}

/* ---- Publish (SetRootPageTable, DeviceLock held) ------------------------------------ */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderSetRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t Root)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    AGXW_G17R_VM *vm;
    uint64_t ttb0, ttb1, readback[2] = {0, 0};
    ULONG where;
    int result;

    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_INVALID_DEVICE_STATE;
    vm = &st->Vm[VmId];
    where = AGXW_G17R_WHERE(VmId, vm->Context, 0);
    /* Bug 4: this VM's own record, so the caller charges its process. */
    if (!vm->Assigned || vm->Context == 0u || vm->EmptyRootCpu == NULL)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_NOT_READY,
                       AGXW_G17_SET_ROOT_NOT_READY, where, Root);
        return AGXW_G17_SET_ROOT_NOT_READY;
    }
    if (Root == 0u || (Root & (AGXW_G17R_PAGE - 1u)) != 0u || (Root >> 48) != 0u)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_ARGUMENT,
                       STATUS_INVALID_PARAMETER, where, Root);
        return STATUS_INVALID_PARAMETER;
    }
    ttb0 = Root | 1u | ((uint64_t)vm->Context << 48);
    ttb1 = AgxwG17rTtb1(st, vm->EmptyRoot, vm->Context);
    if (vm->Published && vm->Ttb[0] == ttb0 && vm->Ttb[1] == ttb1)
        return STATUS_SUCCESS;
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR, where, ttb0);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (st->SharedContext != 0u)
    {
        /* Item 50 (H9): record vm->Root and vm->Ttb[0..1] on any VM; publish
         * into hardware TTBAT[SharedContext] ONLY if this VM is currently
         * active in the slot. Non-current VMs are published on their next
         * submit hand-off without disturbing the active VM. */
        if (st->ActiveSlot == VmId)
        {
            if (vm->Inflight)
            {
                result = agxw_g17_boot_replace_context(st->Boot, vm->Context, ttb0, ttb1);
                if (result != 0)
                {
                    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PUBLISH_FAILED,
                                   result, where, ttb0);
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
                if (vm->Job != NULL && !vm->Stale)
                {
                    vm->Stale = TRUE;
                    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_ROOT_STALE,
                                   STATUS_SUCCESS, where, vm->Ttb[0]);
                }
                st->ActiveRoot = Root;
                vm->LastTlbFlushSeq = st->PteChangeSeqGen;
            }
            else if (vm->Mapper != NULL)
            {
                /* Idle active VM whose root moved: retract hardware TTBAT to
                 * the empty root and reset the VM's mapper so its next submit
                 * hand-off cleanly configures over the new root and aliases pools. */
                uint64_t empty = vm->EmptyRoot | 1u | ((uint64_t)vm->Context << 48);
                result = agxw_g17_boot_replace_context(
                    st->Boot, vm->Context, empty, AgxwG17rTtb1(st, vm->EmptyRoot, vm->Context));
                if (result != 0)
                {
                    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PUBLISH_FAILED,
                                   result, where, empty);
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
                st->ActiveSlot = 0u;
                st->ActiveRoot = 0u;
                vm->LastTlbFlushSeq = st->PteChangeSeqGen;
                AgxwG17rFreeVmMapperLocked(st, vm);
                vm->PoolsAliased = FALSE;
                vm->ObjectCount = 0u;
                if (st->SharedJobOwner == VmId)
                {
                    vm->Job = NULL;
                    st->SharedJobOwner = 0u;
                }
            }
            else
            {
                result = agxw_g17_boot_replace_context(st->Boot, vm->Context, ttb0, ttb1);
                if (result != 0)
                {
                    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PUBLISH_FAILED,
                                   result, where, ttb0);
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
                st->ActiveRoot = Root;
                vm->LastTlbFlushSeq = st->PteChangeSeqGen;
            }
        }
        else if (vm->Published && !vm->Inflight && vm->Mapper != NULL)
        {
            /* Idle non-current VM whose VidMm root moved: drop cached mapper
             * so next submit hand-off configures over the new root. */
            AgxwG17rFreeVmMapperLocked(st, vm);
            vm->PoolsAliased = FALSE;
            vm->ObjectCount = 0u;
            if (st->SharedJobOwner == VmId)
            {
                vm->Job = NULL;
                st->SharedJobOwner = 0u;
            }
        }
        vm->Published = TRUE;
        vm->Root = Root;
        vm->Ttb[0] = ttb0;
        vm->Ttb[1] = ttb1;
        vm->ObjectsVerified = FALSE;
        vm->VerifiedObjectCount = 0u;
        if (st->ActiveSlot == VmId)
        {
            (VOID)agxw_g17_boot_read_context(st->Boot, vm->Context, readback);
            AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT,
                           readback[0] == ttb0 && readback[1] == ttb1
                               ? AGXW_G17_REASON_OK
                               : AGXW_G17_REASON_PUBLISH_FAILED,
                           STATUS_SUCCESS, where, ttb0);
        }
        else
        {
            AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_OK, STATUS_SUCCESS, where,
                           ttb0);
        }
        return STATUS_SUCCESS;
    }
    /* Legacy per-VM TTBAT path (used only when SharedContext == 0 in unit stand-ins). */
    result = (vm->Published || vm->HandOff)
                 ? agxw_g17_boot_replace_context(st->Boot, vm->Context, ttb0, ttb1)
                 : agxw_g17_boot_publish_context(st->Boot, vm->Context, ttb0, ttb1);
    if (result != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PUBLISH_FAILED, result,
                       where, ttb0);
        return result == AGXW_G17_BOOT_ERR_BUSY && !vm->Published && !vm->HandOff
                   ? AGXW_G17_SET_ROOT_SLOT_TAKEN
                   : STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (vm->Published && vm->Job != NULL && !vm->Stale && !vm->HandOff)
    {
        vm->Stale = TRUE;
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_ROOT_STALE, STATUS_SUCCESS,
                       where, vm->Ttb[0]);
    }
    vm->Published = TRUE;
    vm->Root = Root;
    vm->Ttb[0] = ttb0;
    vm->Ttb[1] = ttb1;
    vm->LastTlbFlushSeq = st->PteChangeSeqGen;
    vm->ObjectsVerified = FALSE;
    vm->VerifiedObjectCount = 0u;
    (VOID)agxw_g17_boot_read_context(st->Boot, vm->Context, readback);
    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT,
                   readback[0] == ttb0 && readback[1] == ttb1 ? AGXW_G17_REASON_OK
                                                               : AGXW_G17_REASON_PUBLISH_FAILED,
                   STATUS_SUCCESS, where, ttb0);
    return STATUS_SUCCESS;
}

/* REFUSALS-FATAL bug 4, DeviceLock held: a SetRootPageTable outcome charged
 * to one process (layout and the persisted names in AppleAgxWddm.h). The
 * bind is a success and only counted; a mark is counted and journalled at
 * counts 1, 2, 4, ... of its own count (urgent: written and flushed). */
_Use_decl_annotations_
VOID AgxwG17RenderNoteSetRootLocked(PAGXW_ADAPTER Adapter, ULONG Detail, LONG Status, LONG Count,
                                    ULONG64 Value)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    volatile LONG *counter;
    LONG count;

    if (st == NULL)
        return;
    if (Detail == AGXW_SET_ROOT_ENTRY_COUNT_HONOURED)
    {
        /* A shrink honoured: counted with the entries it found valid; a
         * nonzero one is a finding, written and flushed at the next flush. */
        (VOID)InterlockedIncrement(&st->SetRootEntryCountHonoured);
        if (Count > 0)
        {
            (VOID)InterlockedExchangeAdd(&st->SetRootEntriesValidWhenForced, Count);
            (VOID)InterlockedExchange(&st->JournalUrgent, 1);
        }
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
        return;
    }
    if (Detail == AGXW_SET_ROOT_DESIRED_EMPTY_BOUND)
        counter = &st->SetRootDesiredEmptyBinds;
    else if (Detail == AGXW_SET_ROOT_MARK_ENTRY_COUNT)
        counter = &st->SetRootEntryCountMarks;
    else if (Detail == AGXW_SET_ROOT_MARK_NOT_READY)
        counter = &st->SetRootNotReadyMarks;
    else if (Detail == AGXW_SET_ROOT_MARK_PUBLISH_FAILED)
        counter = &st->SetRootPublishFailedMarks;
    else
        return;
    count = InterlockedIncrement(counter);
    (VOID)InterlockedExchange(&st->JournalDirty, 1);
    if (Detail == AGXW_SET_ROOT_DESIRED_EMPTY_BOUND || count <= 0 || (count & (count - 1)) != 0)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PAGING_DROPPED, Status,
                   agxw_g17_ddi_drop_where(AGXW_RULE_B_OPERATION_SET_ROOT, 2u, 0u, Detail,
                                           Count > 0 ? (uint32_t)Count : 0u),
                   agxw_g17_ddi_drop_detail(Value, (uint32_t)count, 0u, 0, 0, 0));
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderVmRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t *Root)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (Root != NULL)
        *Root = 0;
    if (st == NULL || Root == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT ||
        !st->Vm[VmId].Published)
        return FALSE;
    *Root = st->Vm[VmId].Root;
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderVmWalkLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint32_t *Context,
                                  uint64_t *TtbatPhysical)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || Context == NULL || TtbatPhysical == NULL || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT || !st->Vm[VmId].Published ||
        st->Boot->config.regions[AGXW_G17_REGION_TTBS].cpu == NULL)
        return FALSE;
    *Context = st->Vm[VmId].Context;
    *TtbatPhysical = st->Boot->config.regions[AGXW_G17_REGION_TTBS].physical;
    return TRUE;
}

_Use_decl_annotations_
int AgxwG17RenderTtbsRead64(PAGXW_ADAPTER Adapter, uint64_t Physical, uint64_t *Value)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    const struct agxw_g17_memory_region *r;

    if (st == NULL || Value == NULL)
        return -1;
    r = &st->Boot->config.regions[AGXW_G17_REGION_TTBS];
    if (r->cpu == NULL || r->size < 8u || Physical < r->physical ||
        Physical - r->physical > r->size - 8u || (Physical & 7u) != 0u)
        return -1;
    KeMemoryBarrier();
    *Value = *(volatile const uint64_t *)(r->cpu + (SIZE_T)(Physical - r->physical));
    return 0;
}

_Use_decl_annotations_
int AgxwG17RenderVmTtbsRead64(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t Physical,
                              uint64_t *Value)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    const struct agxw_g17_memory_region *r;

    if (st == NULL || Value == NULL)
        return -1;
    r = &st->Boot->config.regions[AGXW_G17_REGION_TTBS];
    if (r->cpu != NULL && VmId != 0u && VmId < AGXW_VM_CONTEXT_COUNT &&
        st->Vm[VmId].Assigned && st->Vm[VmId].Published && st->Vm[VmId].Context != 0u)
    {
        uint64_t slotPhys = r->physical + (uint64_t)st->Vm[VmId].Context * 16u;
        if (Physical == slotPhys)
        {
            *Value = st->Vm[VmId].Ttb[0];
            return 0;
        }
        if (Physical == slotPhys + 8u)
        {
            *Value = st->Vm[VmId].Ttb[1];
            return 0;
        }
    }
    return AgxwG17RenderTtbsRead64(Adapter, Physical, Value);
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderProcessPublishedLocked(PAGXW_ADAPTER Adapter, HANDLE Process,
                                            uint32_t *Context)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (Context != NULL)
        *Context = 0u;
    if (st == NULL || Process == NULL || st->ActiveSlot == 0u ||
        st->ActiveSlot >= AGXW_VM_CONTEXT_COUNT)
        return FALSE;
    if (!st->Vm[st->ActiveSlot].Assigned || st->Vm[st->ActiveSlot].Process != Process)
        return FALSE;
    if (Context != NULL)
        *Context = st->Vm[st->ActiveSlot].Context;
    return TRUE;
}

static ULONG AgxwG17rUmaCpuBucket(PVOID CpuAddress)
{
    ULONG_PTR page = ((ULONG_PTR)CpuAddress) >> 12;
    return (ULONG)((page ^ (page >> 12) ^ (page >> 24)) & (AGXW_G17R_UMA_BUCKETS - 1u));
}

static ULONG AgxwG17rUmaSharedBucket(uint64_t Pa0)
{
    uint64_t page = Pa0 >> 12;
    return (ULONG)((page ^ (page >> 12) ^ (page >> 24)) & (AGXW_G17R_UMA_BUCKETS - 1u));
}

#define AGXW_G17R_UMA_POOL_MAX 32u
#define AGXW_G17R_UMA_RETIRE_BATCH 16L

_Use_decl_annotations_
VOID AgxwG17RenderDrainRetiredUmaSlabsLocked(PAGXW_ADAPTER Adapter, BOOLEAN FlushTlbFirst)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    AGXW_G17_UMA_SLAB *slab;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (st->UmaRetireHead != NULL)
    {
        if (FlushTlbFirst && InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0)
            AgxwG17SessionTlbiAll();
        slab = st->UmaRetireHead;
        st->UmaRetireHead = NULL;
        while (slab != NULL)
        {
            AGXW_G17_UMA_SLAB *next = slab->RetireNext;
            slab->RetireNext = NULL;
            (VOID)InterlockedDecrement(&st->UmaRetirePending);
            if (st->UmaFreeCount < AGXW_G17R_UMA_POOL_MAX && !Adapter->Stopping)
            {
                slab->RetireNext = st->UmaFreeHead;
                st->UmaFreeHead = slab;
                st->UmaFreeCount++;
            }
            else
            {
                MmFreeContiguousMemorySpecifyCache(slab->RawBase, AGXW_G17R_UMA_ALLOC_BYTES, MmCached);
                ExFreePoolWithTag(slab, AGXW_G17R_UMA_TAG);
                (VOID)InterlockedDecrement(&st->UmaSlabsLive);
                (VOID)InterlockedIncrement(&st->UmaSlabsFreed);
            }
            slab = next;
        }
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
    }
    if (Adapter->Stopping && st->UmaFreeHead != NULL)
    {
        slab = st->UmaFreeHead;
        st->UmaFreeHead = NULL;
        st->UmaFreeCount = 0u;
        while (slab != NULL)
        {
            AGXW_G17_UMA_SLAB *next = slab->RetireNext;
            MmFreeContiguousMemorySpecifyCache(slab->RawBase, AGXW_G17R_UMA_ALLOC_BYTES, MmCached);
            ExFreePoolWithTag(slab, AGXW_G17R_UMA_TAG);
            (VOID)InterlockedDecrement(&st->UmaSlabsLive);
            (VOID)InterlockedIncrement(&st->UmaSlabsFreed);
            slab = next;
        }
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderFlushAsidLocked(PAGXW_ADAPTER Adapter, uint32_t Context)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    /* Boot 183 verified native OS-form ASID invalidation (TLBI ASIDE1OS).
     * Never touch hardware after GPU power-off. */
    if (InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0)
    {
        if (Context != 0u)
            AgxwG17SessionTlbiAsid(Context);
        else
            AgxwG17SessionTlbiAll();
    }
    if (st != NULL)
    {
        for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
        {
            if (!st->Vm[v].Assigned)
                continue;
            if (Context == 0u ||
                (st->SharedContext != 0u ? (v == st->ActiveSlot && st->Vm[v].Context == Context)
                                         : (st->Vm[v].Context == Context)))
                st->Vm[v].LastTlbFlushSeq = st->PteChangeSeqGen;
        }
        if (st->UmaRetireHead != NULL &&
            (Context == 0u ||
             InterlockedCompareExchange(&st->UmaRetirePending, 0, 0) >= AGXW_G17R_UMA_RETIRE_BATCH))
            AgxwG17RenderDrainRetiredUmaSlabsLocked(Adapter, Context != 0u);
        (VOID)InterlockedIncrement(&st->FlushTlb);
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderNoteFlushTlb(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    /* Global invalidation (TLBI VMALLE1OS), used for multi-owner revokes,
     * aperture unmaps, and FLUSH_TLB. Not after GPU off. */
    if (InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0)
        AgxwG17SessionTlbiAll();
    if (st != NULL)
    {
        for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
        {
            if (st->Vm[v].Assigned)
                st->Vm[v].LastTlbFlushSeq = st->PteChangeSeqGen;
        }
        if (st->UmaRetireHead != NULL)
            AgxwG17RenderDrainRetiredUmaSlabsLocked(Adapter, FALSE);
        (VOID)InterlockedIncrement(&st->FlushTlb);
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderNotePteChangeLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG v;

    if (st == NULL)
        return;
    if (Process == NULL)
        AgxwBumpUatMutationGenerationLocked(Adapter);
    st->PteChangeSeqGen++;
    for (v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        if (!st->Vm[v].Assigned)
            continue;
        if (Process == NULL || st->Vm[v].Process == Process)
            st->Vm[v].LastPteChangeSeq = st->PteChangeSeqGen;
    }
}

uint64_t AgxwG17RenderVmUatGenLocked(PAGXW_ADAPTER Adapter, ULONG VmId)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    if (st == NULL || VmId == 0u || VmId >= AGXW_G17R_SLOTS || !st->Vm[VmId].Assigned)
        return 0u;
    return st->Vm[VmId].LastPteChangeSeq;
}

_Use_decl_annotations_
VOID AgxwG17RenderFlushTlbForRootLocked(PAGXW_ADAPTER Adapter, HANDLE Process,
                                        uint64_t RootPhysical)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG matched = 0u;
    ULONG active_matched = 0u;
    uint32_t active_ctx = 0u;
    BOOLEAN dirty = FALSE;
    ULONG v;

    if (st == NULL || Process == NULL || RootPhysical == 0u ||
        (st->UmaRetireHead != NULL &&
         InterlockedCompareExchange(&st->UmaRetirePending, 0, 0) >= AGXW_G17R_UMA_RETIRE_BATCH))
    {
        AgxwG17RenderNoteFlushTlb(Adapter);
        return;
    }
    for (v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        const AGXW_G17R_VM *vm = &st->Vm[v];
        BOOLEAN is_active;

        if (!vm->Assigned || !vm->Published || vm->Root != RootPhysical)
            continue;
        if (vm->Process != Process)
        {
            AgxwG17RenderNoteFlushTlb(Adapter);
            return;
        }
        matched++;
        is_active = st->SharedContext != 0u ? (v == st->ActiveSlot) : TRUE;
        if (is_active)
        {
            active_matched++;
            active_ctx = vm->Context;
            if (vm->LastPteChangeSeq > vm->LastTlbFlushSeq)
                dirty = TRUE;
        }
    }
    if (matched == 0u ||
        (st->ActiveSlot != 0u && st->ActiveRoot == RootPhysical && active_matched == 0u))
    {
        AgxwG17RenderNoteFlushTlb(Adapter);
        return;
    }
    if (active_matched == 0u || !dirty)
    {
        KeMemoryBarrier();
        return;
    }
    if (st->SharedContext != 0u && active_matched == 1u && active_ctx != 0u)
        AgxwG17RenderFlushAsidLocked(Adapter, active_ctx);
    else
        AgxwG17RenderNoteFlushTlb(Adapter);
}

/* ---- Dynamic UMA shadow slabs (BuildPagingBuffer, DeviceLock held, PASSIVE) --------- */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderLeaseShadowPageEx(
    PAGXW_ADAPTER Adapter,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    BOOLEAN Shared,
    uint64_t *Physical,
    PVOID *CpuAddress,
    BOOLEAN *ExistingOut)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    PHYSICAL_ADDRESS low, high, boundary;
    PVOID raw, aligned;
    uint64_t pa;
    AGXW_G17_UMA_SLAB *slab;
    ULONG cpuBucket;
    LONG live, peak;
    BOOLEAN trackShared = Shared && SourcePa != NULL && SourcePa[0] != 0u;

    if (Physical != NULL)
        *Physical = 0u;
    if (CpuAddress != NULL)
        *CpuAddress = NULL;
    if (ExistingOut != NULL)
        *ExistingOut = FALSE;
    if (st == NULL || Physical == NULL || CpuAddress == NULL ||
        st->UmaCpuBuckets == NULL || st->UmaSharedBuckets == NULL ||
        KeGetCurrentIrql() > APC_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    if (trackShared)
    {
        ULONG sBucket = AgxwG17rUmaSharedBucket(SourcePa[0]);
        for (slab = st->UmaSharedBuckets[sBucket]; slab != NULL; slab = slab->SharedNext)
        {
            if (slab->SourcePa[0] == SourcePa[0] &&
                slab->SourcePa[1] == SourcePa[1] &&
                slab->SourcePa[2] == SourcePa[2] &&
                slab->SourcePa[3] == SourcePa[3])
            {
                slab->RefCount++;
                (VOID)InterlockedIncrement(&st->UmaSharedHits);
                (VOID)InterlockedExchange(&st->JournalDirty, 1);
                *Physical = slab->Physical;
                *CpuAddress = slab->AlignedCpu;
                if (ExistingOut != NULL)
                    *ExistingOut = TRUE;
                return STATUS_SUCCESS;
            }
        }
    }

    if (st->UmaFreeHead != NULL)
    {
        slab = st->UmaFreeHead;
        st->UmaFreeHead = slab->RetireNext;
        slab->RetireNext = NULL;
        st->UmaFreeCount--;
        raw = slab->RawBase;
        aligned = slab->AlignedCpu;
        pa = slab->Physical;
        RtlZeroMemory(aligned, AGXW_G17R_PAGE);
        KeMemoryBarrier();
        slab->CpuNext = NULL;
        slab->SharedNext = NULL;
        slab->RefCount = 1;
        slab->Shared = trackShared;
        if (trackShared)
        {
            ULONG sBucket = AgxwG17rUmaSharedBucket(SourcePa[0]);
            for (SIZE_T i = 0u; i < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; i++)
                slab->SourcePa[i] = SourcePa[i];
            slab->SharedNext = st->UmaSharedBuckets[sBucket];
            st->UmaSharedBuckets[sBucket] = slab;
        }
        cpuBucket = AgxwG17rUmaCpuBucket(aligned);
        slab->CpuNext = st->UmaCpuBuckets[cpuBucket];
        st->UmaCpuBuckets[cpuBucket] = slab;
        (VOID)InterlockedIncrement(&st->UmaSlabsLeased);
        *Physical = pa;
        *CpuAddress = aligned;
        return STATUS_SUCCESS;
    }

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((UINT64_C(1) << 42) - 1u);
    boundary.QuadPart = 0;
    raw = MmAllocateContiguousMemorySpecifyCacheNode(
        AGXW_G17R_UMA_ALLOC_BYTES, low, high, boundary, MmCached, MM_ANY_NODE_OK);
    if (raw == NULL)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_ALLOCATION,
                       STATUS_INSUFFICIENT_RESOURCES, 0, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    /* Windows ARM64 allocates 4 KiB-aligned contiguous runs whose virtual and
     * physical alignments mod 16 KiB are independent. Align using the physical
     * address (matching AppleAgxWddmUnifiedGpu.c, Memory.c, and Paging.c) rather than
     * the virtual address so the carved 16 KiB slab is always physically 16 KiB
     * aligned even after RAM fragmentation. */
    {
        uint64_t raw_pa = (uint64_t)MmGetPhysicalAddress(raw).QuadPart;
        SIZE_T pa_offset = (SIZE_T)((AGXW_G17R_PAGE - (raw_pa & (AGXW_G17R_PAGE - 1u))) &
                                    (AGXW_G17R_PAGE - 1u));
        if (raw_pa == 0u || pa_offset > AGXW_G17R_UMA_ALLOC_BYTES - AGXW_G17R_PAGE)
        {
            MmFreeContiguousMemorySpecifyCache(raw, AGXW_G17R_UMA_ALLOC_BYTES, MmCached);
            return STATUS_DRIVER_INTERNAL_ERROR;
        }
        aligned = (PVOID)((PUCHAR)raw + pa_offset);
        pa = (uint64_t)MmGetPhysicalAddress(aligned).QuadPart;
        if (pa == 0u || pa != raw_pa + (uint64_t)pa_offset ||
            (pa & (AGXW_G17R_PAGE - 1u)) != 0u ||
            pa > (UINT64_C(1) << 42) - AGXW_G17R_PAGE)
        {
            MmFreeContiguousMemorySpecifyCache(raw, AGXW_G17R_UMA_ALLOC_BYTES, MmCached);
            return STATUS_DRIVER_INTERNAL_ERROR;
        }
    }
    RtlZeroMemory(aligned, AGXW_G17R_PAGE);
    KeMemoryBarrier();

    slab = (AGXW_G17_UMA_SLAB *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*slab), AGXW_G17R_UMA_TAG);
    if (slab == NULL)
    {
        MmFreeContiguousMemorySpecifyCache(raw, AGXW_G17R_UMA_ALLOC_BYTES, MmCached);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    slab->RawBase = raw;
    slab->AlignedCpu = aligned;
    slab->Physical = pa;
    slab->RefCount = 1;
    slab->Shared = trackShared;
    if (trackShared)
    {
        ULONG sBucket = AgxwG17rUmaSharedBucket(SourcePa[0]);
        for (SIZE_T i = 0u; i < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; i++)
            slab->SourcePa[i] = SourcePa[i];
        slab->SharedNext = st->UmaSharedBuckets[sBucket];
        st->UmaSharedBuckets[sBucket] = slab;
    }
    cpuBucket = AgxwG17rUmaCpuBucket(aligned);
    slab->CpuNext = st->UmaCpuBuckets[cpuBucket];
    st->UmaCpuBuckets[cpuBucket] = slab;

    live = InterlockedIncrement(&st->UmaSlabsLive);
    (VOID)InterlockedIncrement(&st->UmaSlabsLeased);
    do {
        peak = InterlockedCompareExchange(&st->UmaSlabsPeak, 0, 0);
        if (live <= peak)
            break;
    } while (InterlockedCompareExchange(&st->UmaSlabsPeak, live, peak) != peak);
    (VOID)InterlockedExchange(&st->JournalDirty, 1);

    *Physical = pa;
    *CpuAddress = aligned;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwG17RenderLeaseShadowPage(PAGXW_ADAPTER Adapter, uint64_t *Physical,
                                      PVOID *CpuAddress)
{
    return AgxwG17RenderLeaseShadowPageEx(Adapter, NULL, FALSE, Physical, CpuAddress, NULL);
}

_Use_decl_annotations_
VOID AgxwG17RenderShadowReleasedEx(PAGXW_ADAPTER Adapter, PVOID CpuAddress, BOOLEAN Immediate)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG cpuBucket;
    AGXW_G17_UMA_SLAB **link;
    AGXW_G17_UMA_SLAB *slab;

    if (st == NULL || CpuAddress == NULL || st->UmaCpuBuckets == NULL)
        return;
    cpuBucket = AgxwG17rUmaCpuBucket(CpuAddress);
    link = &st->UmaCpuBuckets[cpuBucket];
    while (*link != NULL && (*link)->AlignedCpu != CpuAddress)
        link = &(*link)->CpuNext;
    slab = *link;
    if (slab == NULL)
        return;
    if (--slab->RefCount > 0)
        return;

    *link = slab->CpuNext;
    slab->CpuNext = NULL;
    if (slab->Shared && st->UmaSharedBuckets != NULL)
    {
        ULONG sBucket = AgxwG17rUmaSharedBucket(slab->SourcePa[0]);
        AGXW_G17_UMA_SLAB **slink = &st->UmaSharedBuckets[sBucket];
        while (*slink != NULL && *slink != slab)
            slink = &(*slink)->SharedNext;
        if (*slink == slab)
            *slink = slab->SharedNext;
        slab->SharedNext = NULL;
    }

    if (Immediate && KeGetCurrentIrql() <= APC_LEVEL)
    {
        MmFreeContiguousMemorySpecifyCache(slab->RawBase, AGXW_G17R_UMA_ALLOC_BYTES, MmCached);
        ExFreePoolWithTag(slab, AGXW_G17R_UMA_TAG);
        (VOID)InterlockedDecrement(&st->UmaSlabsLive);
        (VOID)InterlockedIncrement(&st->UmaSlabsFreed);
    }
    else
    {
        slab->RetireNext = st->UmaRetireHead;
        st->UmaRetireHead = slab;
        (VOID)InterlockedIncrement(&st->UmaRetirePending);
    }
    (VOID)InterlockedExchange(&st->JournalDirty, 1);
}

_Use_decl_annotations_
VOID AgxwG17RenderShadowReleased(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG live;

    if (st == NULL)
        return;
    do
    {
        live = InterlockedCompareExchange(&st->ShadowLive, 0, 0);
        if (live <= 0)
            return;
    } while (InterlockedCompareExchange(&st->ShadowLive, live - 1, live) != live);
    (VOID)InterlockedExchange(&st->JournalDirty, 1);
}

BOOLEAN AgxwG17RenderHasLiveShadowSlabs(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    return st != NULL && InterlockedCompareExchange(&st->UmaSlabsLive, 0, 0) > 0;
}

/* ---- Submit (SubmitCommandVirtual, DeviceLock held, PASSIVE) ------------------------- */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderResolveContextLocked(PAGXW_ADAPTER Adapter, HANDLE hContext,
                                           PAGXW_CONTEXT *Context, uint32_t *VmId)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    struct agxw_context_slot slot;

    if (Context != NULL)
        *Context = NULL;
    if (VmId != NULL)
        *VmId = 0;
    if (Adapter == NULL || Context == NULL || VmId == NULL || context == NULL ||
        context->Magic != AGXW_CONTEXT_MAGIC || context->Adapter != Adapter ||
        context->Device == NULL || context->SystemContext || context->InternalContext ||
        context->Device->Magic != AGXW_DEVICE_MAGIC || context->Device->Adapter != Adapter ||
        context->ContextId == 0u || context->Generation == 0u ||
        context->Device->VmId == 0u || context->Device->VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_INVALID_HANDLE;
    if (!Adapter->ContextBackendInstalled || Adapter->Stopping || !Adapter->Started)
        return STATUS_DEVICE_NOT_READY;
    if (agxw_context_lookup(&Adapter->ContextTable, context->ContextId, context->Generation,
                            &slot) != AGXW_CONTEXT_OK ||
        slot.description.vm_id != context->Device->VmId ||
        (slot.description.private_flags & AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u ||
        slot.backend_cookie != context->ContextId)
        return STATUS_INVALID_HANDLE;
    *Context = context;
    *VmId = context->Device->VmId;
    return STATUS_SUCCESS;
}

/* DeviceLock held, after every push and pop of the fence ring. */
static VOID AgxwG17rSyncOutstanding(AGXW_G17R_STATE *St)
{
    const struct agxw_vm_g17_fence *head =
        St->Fences.count != 0u ? &St->Fences.entries[St->Fences.head] : NULL;

    (VOID)InterlockedExchange64(&St->FenceSnapshot,
                                (LONG64)agxw_vm_g17_fence_snapshot(&St->Fences));
    (VOID)InterlockedExchange(&St->Outstanding, (LONG)St->Fences.count);
    AgxwG17rSyncHeadNotifyLocked(St);
    /* A9: the stall clock of a head starts when it becomes the head. */
    agxw_g17_stall_follow(&St->Stall, head != NULL, head != NULL ? head->fence : 0u,
                          head != NULL ? head->slot : 0u, KeQueryInterruptTime());
}

/* Boot 2 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md L1-L16):
 * a lost session's stop. DeviceLock held. Every exit that loses the session
 * runs it before it drops or reports any fence the session held, and before
 * Lost is set (AgxwG17rDropOutstanding, AgxwG17rLose). After a loss a reset
 * reports success at once (AgxwG17RenderTimeout) and a FAULTED fence starts
 * one, so Windows takes back the memory of every dropped or faulted packet:
 * the GPU must be off first.
 *   1. The session faulted (agxw_g17_boot_fault: the first failure recorded
 *      is kept, both firmware CPUs asked to stop), unless it already is.
 *   2. The GPU off (AgxwG17SessionGpuOffLocked): the firmware stopped on both
 *      roles, confirmed by the retained stop's readback (CPU_CONTROL & 0x30
 *      clear and CPU_STATUS & 0x23 == 0x22 on each, every 1 ms for up to
 *      2.5 s), then GFX and GPX power-gated, each confirmed by PS_ACTUAL; the
 *      adapter dead until reboot (G17GpuOff). A stopped firmware alone is not
 *      enough: work already kicked to the hardware can outlive it.
 * A session whose firmware never started has nothing to stop. An off that
 * cannot be confirmed (a role never reads stopped, a domain never reads OFF,
 * or not PASSIVE) stops the system here, after the journal line, with
 * nothing dropped or reported: anything else would hand Windows memory the
 * GPU may still write. Journal: SERVICE / LOST, status the off's, where the
 * step, detail Tag << 32 | Result (confirmed) or the last values read. */
typedef struct _AGXW_G17R_HALT_CH1 {
    uint32_t role;
    uint32_t ordinal;
    uint8_t raw[AGXW_G17_REPORT_BYTES];
} AGXW_G17R_HALT_CH1;

typedef struct _AGXW_G17R_HALT_SNAPSHOT {
    uint32_t magic; /* 'G7SH' = 0x48533747 */
    uint32_t version;
    int32_t result;
    uint32_t tag;
    uint32_t step;
    uint32_t reserved0;
    uint64_t last;
    int32_t boot_status;
    uint32_t boot_failed_stage;
    uint64_t boot_detail;
    uint32_t boot_recovery_events;
    uint32_t boot_reports_drained;
    uint32_t role_crashed[2];
    uint32_t role_unexpected[2];
    uint64_t role_last_unexpected[2];
    uint32_t ch0_seen;
    uint32_t first_recovery;
    uint32_t rec_role;
    uint32_t rec_ordinal;
    uint32_t rec_slot;
    uint32_t ch1_seen;
    uint8_t rec_raw[AGXW_G17_REPORT_BYTES];
    uint32_t job_failed_stage;
    int32_t job_status;
    uint64_t job_detail;
    uint32_t job_generation;
    uint32_t job_submitted_generation;
    uint32_t job_inflight_count;
    uint32_t job_active_target_slot;
    uint32_t job_target_cache_count;
    uint32_t job_width;
    uint32_t job_height;
    uint32_t job_layers;
    uint64_t job_utile_config;
    uint64_t job_tib_blocks;
    uint64_t job_encoder;
    uint64_t job_tilemap;
    uint64_t job_tpc;
    uint64_t job_deflake_3;
    uint64_t job_depth_buffer;
    uint64_t job_stencil_buffer;
    uint32_t job_outer_head;
    uint32_t st_inflight_slot;
    uint32_t st_active_slot;
    uint32_t st_shared_job_owner;
    uint32_t st_pipeline_hits;
    uint32_t st_target_cache_hits;
    uint32_t st_target_cache_misses;
    uint32_t st_target_geom_switches;
    uint32_t st_handoff_switches;
    uint32_t vm_inflight_count;
    uint32_t inflight_gen[AGXW_G17_JOB_MAX_INFLIGHT];
    uint32_t inflight_fence[AGXW_G17_JOB_MAX_INFLIGHT];
    uint32_t inflight_tslot[AGXW_G17_JOB_MAX_INFLIGHT];
    uint32_t last_gen[4];
    int32_t last_gen_status[4];
    uint32_t last_gen_polls[4];
    uint32_t last_gen_tib[4];
    uint64_t last_gen_draw_cnt[4];
    uint64_t last_gen_done_cnt[4];
    /* v2 postmortem & firmware trace context */
    uint32_t final_outer[3];
    uint32_t final_inner[6];
    uint32_t final_progress[5];
    uint32_t final_scheduler[2];
    uint64_t final_job_list[2];
    uint64_t final_signalled[2];
    uint64_t pm_draw_counter;
    uint64_t pm_failure_counter;
    uint32_t pm_taken;
    uint32_t ch1_kept;
    int32_t pm_view_status[AGXW_G17_JOB_VIEWS];
    uint8_t pm_recovery[0x80];
    uint8_t pm_classifier[0x80];
    uint8_t pm_timestamps[0x20];
    uint8_t pm_ta_status[0x40];
    uint8_t pm_event_state[0x40];
    uint8_t pm_event_ring0[0x80];
    AGXW_G17R_HALT_CH1 ch1_tail[16];
} AGXW_G17R_HALT_SNAPSHOT;

static volatile const AGXW_G17R_HALT_SNAPSHOT *g_AgxwLastHaltSnapPtr;

static VOID AgxwG17rHaltLocked(AGXW_G17R_STATE *St, LONG Result, ULONG Tag)
{
    ULONG step = 0u;
    ULONG64 last = 0u;
    NTSTATUS status;
    AGXW_G17R_HALT_SNAPSHOT snap;

    if (InterlockedCompareExchange(&St->Adapter->G17GpuOff, 0, 0) != 0)
        return;
    if (St->Boot == NULL || !St->Boot->attempted || St->Boot->trace.cpu_started_mask == 0u)
        return;
    if (!St->Boot->faulted)
        agxw_g17_boot_fault(St->Boot,
                            Result < 0 && Result >= -64 ? (int)Result : AGXW_G17_JOB_ERR_STATE,
                            ((uint64_t)Tag << 32) | (ULONG)Result);
    status = AgxwG17SessionGpuOffLocked(St->Adapter, &step, &last);
    AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_LOST, status, step,
                   NT_SUCCESS(status) ? ((ULONGLONG)Tag << 32) | (ULONG)Result : last);
    if (NT_SUCCESS(status))
        return;
    /* Preserve full firmware/job fault evidence on the crashing thread's stack
     * so Windows small minidumps always capture the exact recovery record. */
    RtlZeroMemory(&snap, sizeof(snap));
    snap.magic = 0x48533747u; /* 'G7SH' */
    snap.version = 2u;
    snap.result = Result;
    snap.tag = Tag;
    snap.step = step;
    snap.last = last;
    if (St->Boot != NULL)
    {
        const struct agxw_g17_boot *b = St->Boot;
        snap.boot_status = b->trace.status;
        snap.boot_failed_stage = b->trace.failed_stage;
        snap.boot_detail = b->trace.detail;
        snap.boot_recovery_events = b->trace.recovery_events;
        snap.boot_reports_drained = b->trace.reports_drained;
        for (uint32_t r = 0u; r < AGXW_G17_ROLES; r++)
        {
            snap.role_crashed[r] = b->roles[r].crashed;
            snap.role_unexpected[r] = b->trace.role[r].unexpected;
            snap.role_last_unexpected[r] = b->trace.role[r].last_unexpected;
        }
        snap.ch0_seen = b->report_log.channel0_seen;
        snap.first_recovery = b->report_log.first_recovery;
        snap.ch1_seen = b->report_log.channel1_seen;
        snap.ch1_kept = b->report_log.channel1_kept;
        if (b->report_log.first_recovery < AGXW_G17_REPORT_LOG_CHANNEL0)
        {
            const struct agxw_g17_report_entry *re =
                &b->report_log.channel0[b->report_log.first_recovery];
            snap.rec_role = re->role;
            snap.rec_ordinal = re->ordinal;
            snap.rec_slot = re->slot;
            RtlCopyMemory(snap.rec_raw, re->raw, sizeof(snap.rec_raw));
        }
        {
            uint32_t kept = b->report_log.channel1_kept;
            uint32_t count = kept < 16u ? kept : 16u;
            uint32_t start = kept - count;
            for (uint32_t i = 0u; i < count; i++)
            {
                const struct agxw_g17_report_entry *e =
                    &b->report_log.channel1[(start + i) % AGXW_G17_REPORT_LOG_CHANNEL1];
                snap.ch1_tail[i].role = e->role;
                snap.ch1_tail[i].ordinal = e->ordinal;
                RtlCopyMemory(snap.ch1_tail[i].raw, e->raw, sizeof(snap.ch1_tail[i].raw));
            }
        }
    }
    {
        const struct agxw_g17_job *job = St->SharedJob;
        ULONG ownerSlot = St->SharedJobOwner;
        if (job == NULL && St->InflightSlot > 0u && St->InflightSlot < AGXW_G17R_SLOTS)
        {
            job = St->Vm[St->InflightSlot].Job;
            ownerSlot = St->InflightSlot;
        }
        if (ownerSlot > 0u && ownerSlot < AGXW_G17R_SLOTS)
        {
            const AGXW_G17R_VM *ovm = &St->Vm[ownerSlot];
            snap.vm_inflight_count = ovm->InflightCount;
            for (uint32_t k = 0u; k < ovm->InflightCount && k < AGXW_G17_JOB_MAX_INFLIGHT; k++)
            {
                const uint32_t idx = (ovm->InflightHead + k) & (AGXW_G17_JOB_MAX_INFLIGHT - 1u);
                snap.inflight_gen[k] = ovm->InflightSlots[idx].Generation;
                snap.inflight_fence[k] = ovm->InflightSlots[idx].Fence;
                snap.inflight_tslot[k] = ovm->InflightSlots[idx].Compute ? 1u : 0u;
            }
        }
        if (job != NULL)
        {
            snap.job_failed_stage = job->trace.failed_stage;
            snap.job_status = job->trace.status;
            snap.job_detail = job->trace.detail;
            snap.job_generation = job->generation;
            snap.job_submitted_generation = job->submitted_generation;
            snap.job_inflight_count = job->inflight_count;
            snap.job_active_target_slot = job->active_target_slot;
            snap.job_target_cache_count = job->target_cache_count;
            snap.job_width = job->parameters.width;
            snap.job_height = job->parameters.height;
            snap.job_layers = job->parameters.layers;
            snap.job_utile_config = job->parameters.utile_config;
            snap.job_tib_blocks = job->parameters.tib_blocks;
            snap.job_encoder = job->parameters.encoder;
            snap.job_tilemap = job->parameters.tilemap;
            snap.job_tpc = job->parameters.tpc;
            snap.job_deflake_3 = job->parameters.deflake_3;
            snap.job_depth_buffer = job->parameters.depth_buffer;
            snap.job_stencil_buffer = job->parameters.stencil_buffer;
            snap.job_outer_head = job->outer_head;
            RtlCopyMemory(snap.final_outer, job->trace.outer[AGXW_G17_JOB_SNAP_FINAL],
                          sizeof(snap.final_outer));
            RtlCopyMemory(snap.final_inner, job->trace.inner[AGXW_G17_JOB_SNAP_FINAL],
                          sizeof(snap.final_inner));
            RtlCopyMemory(snap.final_progress, job->trace.progress[AGXW_G17_JOB_SNAP_FINAL],
                          sizeof(snap.final_progress));
            RtlCopyMemory(snap.final_scheduler, job->trace.scheduler, sizeof(snap.final_scheduler));
            RtlCopyMemory(snap.final_job_list, job->trace.job_list, sizeof(snap.final_job_list));
            RtlCopyMemory(snap.final_signalled, job->trace.signalled, sizeof(snap.final_signalled));
            snap.pm_taken = job->postmortem.taken;
            snap.pm_draw_counter = job->postmortem.draw_counter;
            snap.pm_failure_counter = job->postmortem.failure_counter;
            RtlCopyMemory(snap.pm_view_status, job->postmortem.view_status,
                          sizeof(snap.pm_view_status));
            RtlCopyMemory(snap.pm_recovery, job->postmortem.recovery, sizeof(snap.pm_recovery));
            RtlCopyMemory(snap.pm_classifier, job->postmortem.classifier, sizeof(snap.pm_classifier));
            RtlCopyMemory(snap.pm_timestamps, job->postmortem.timestamps, sizeof(snap.pm_timestamps));
            RtlCopyMemory(snap.pm_ta_status, job->postmortem.ta_status, sizeof(snap.pm_ta_status));
            RtlCopyMemory(snap.pm_event_state, job->postmortem.event_state,
                          sizeof(snap.pm_event_state));
            RtlCopyMemory(snap.pm_event_ring0, job->postmortem.event_ring[0],
                          sizeof(snap.pm_event_ring0));
            {
                uint32_t base = job->submitted_generation != 0u ? job->submitted_generation : job->generation;
                for (uint32_t k = 0u; k < 4u; k++)
                {
                    if (base > k)
                    {
                        const struct agxw_g17_job_generation *gr =
                            agxw_g17_job_generation_record(job, base - k);
                        if (gr != NULL)
                        {
                            snap.last_gen[k] = gr->generation;
                            snap.last_gen_status[k] = gr->status;
                            snap.last_gen_polls[k] = gr->polls;
                            snap.last_gen_tib[k] = gr->tib_blocks;
                            snap.last_gen_draw_cnt[k] = gr->draw_counter;
                            snap.last_gen_done_cnt[k] = gr->done_counter;
                        }
                    }
                }
            }
        }
    }
    snap.st_inflight_slot = St->InflightSlot;
    snap.st_active_slot = St->ActiveSlot;
    snap.st_shared_job_owner = St->SharedJobOwner;
    snap.st_pipeline_hits = (uint32_t)InterlockedCompareExchange(&St->PipelineHits, 0, 0);
    snap.st_target_cache_hits = (uint32_t)InterlockedCompareExchange(&St->TargetCacheHits, 0, 0);
    snap.st_target_cache_misses = (uint32_t)InterlockedCompareExchange(&St->TargetCacheMisses, 0, 0);
    snap.st_target_geom_switches = (uint32_t)InterlockedCompareExchange(&St->TargetGeomSwitches, 0, 0);
    snap.st_handoff_switches = (uint32_t)InterlockedCompareExchange(&St->HandOffSwitches, 0, 0);
    g_AgxwLastHaltSnapPtr = &snap;
    KeMemoryBarrier();
    KeBugCheckEx(VIDEO_TDR_FAILURE, (ULONG_PTR)St->Adapter, AGXW_G17R_HALT_BUGCHECK, step,
                 (ULONG_PTR)last);
}

/* After a loss: nothing still queued or running is ever reported, except the
 * fence the failure belongs to (already FAULTED). Every pending queue is
 * emptied the same way, live and retained. Boot 2: only once the GPU is off
 * (AgxwG17rHaltLocked; at once when it already is). */
static VOID AgxwG17rDropOutstanding(AGXW_G17R_STATE *St)
{
    AgxwG17rHaltLocked(St, AGXW_G17_JOB_ERR_STATE, AGXW_G17R_HALT_DROP);
    (VOID)agxw_vm_g17_fence_drop(&St->Fences, AGXW_VM_G17_ALL_SLOTS);
    if (St->PendingQueue != NULL)
    {
        for (ULONG p = 0; p < AGXW_G17R_PENDING_GLOBAL; p++)
            AgxwPrimaryWritesQuarantineLocked(St->Adapter, &St->PendingQueue[p].PrimaryWrites);
    }
    St->InflightSlot = 0u;
    St->PendingHead = 0u;
    St->PendingCount = 0u;
    (VOID)InterlockedExchange(&St->FastPollNeeded, 0);
    AgxwG17rSyncHeadNotifyLocked(St);
    (VOID)KeSetEvent(&St->WorkRetiredEvent, IO_NO_INCREMENT, FALSE);
    for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
    {
        for (ULONG k = 0; k < AGXW_G17_JOB_MAX_INFLIGHT; k++)
            AgxwPrimaryWritesQuarantineLocked(St->Adapter,
                                              &St->Vm[v].InflightSlots[k].PrimaryWrites);
        RtlZeroMemory(St->Vm[v].InflightSlots, sizeof(St->Vm[v].InflightSlots));
        St->Vm[v].InflightHead = 0u;
        St->Vm[v].InflightTail = 0u;
        St->Vm[v].InflightCount = 0u;
        AgxwG17rVmSyncHead(&St->Vm[v]);
        if (St->Vm[v].Pending != NULL)
            for (ULONG p = 0; p < AGXW_G17R_PENDING; p++)
                AgxwPrimaryWritesQuarantineLocked(St->Adapter,
                    &St->Vm[v].Pending[p].PrimaryWrites);
        St->Vm[v].PendingCount = 0;
        St->Vm[v].PendingHead = 0;
    }
}

static VOID AgxwG17rCaptureFaultVdmLocked(struct agxw_g17_job *Job)
{
    uint64_t enc;
    uint32_t done = 0u;
    uint64_t pte0 = 0u;
    uint32_t hdr[6];

    if (Job == NULL || !Job->faulted || Job->vm == NULL || Job->ops.read_physical == NULL ||
        Job->parameters.encoder == 0u || KeGetCurrentIrql() > APC_LEVEL)
        return;
    enc = Job->parameters.encoder;
    RtlZeroMemory(Job->word_scan_buf, 2048u);
    while (done < 2024u)
    {
        uint64_t at = enc + done;
        uint64_t page = at & ~((uint64_t)AGXW_G17R_PAGE - 1u);
        uint32_t pageOff = (uint32_t)(at - page);
        uint32_t chunk = (uint32_t)AGXW_G17R_PAGE - pageOff;
        uint64_t pa = 0u, pte = 0u;

        if (chunk > 2024u - done)
            chunk = 2024u - done;
        if (agxw_kernel_uat_translate(Job->vm, page, &pa, &pte) != 0)
        {
            if (done == 0u)
                pte0 = UINT64_C(0xdead0001);
            break;
        }
        if (done == 0u)
            pte0 = pte;
        if (Job->ops.read_physical(Job->ops.context,
                                   (pa & ~((uint64_t)AGXW_G17R_PAGE - 1u)) + pageOff,
                                   Job->word_scan_buf + 24u + done, chunk) != 0)
        {
            if (done == 0u)
                pte0 = UINT64_C(0xdead0002);
            break;
        }
        done += chunk;
    }
    hdr[0] = 0x4644564du; /* 'VDMF' */
    hdr[1] = done;
    hdr[2] = (uint32_t)(enc & 0xffffffffu);
    hdr[3] = (uint32_t)(enc >> 32);
    hdr[4] = (uint32_t)(pte0 & 0xffffffffu);
    hdr[5] = (uint32_t)(pte0 >> 32);
    RtlCopyMemory(Job->word_scan_buf, hdr, sizeof(hdr));
}

/* Boot 2: Lost is set only once the GPU is off (AgxwG17rHaltLocked), so a
 * reset that reads it never reports success over a running GPU. */
static VOID AgxwG17rLose(AGXW_G17R_STATE *St, struct agxw_g17_job *Job, LONG Result)
{
    ULONG slot = St->InflightSlot != 0u ? St->InflightSlot : St->ActiveSlot;
    if (slot != 0u && slot < AGXW_G17R_SLOTS && St->Vm[slot].Process != NULL)
    {
        PAGXW_PROCESS proc = (PAGXW_PROCESS)St->Vm[slot].Process;
        if (proc->Magic == AGXW_PROCESS_MAGIC)
            (VOID)InterlockedCompareExchange(&St->FaultPid,
                                             (LONG)(ULONG_PTR)proc->OwnerProcessId, 0);
    }
    AgxwG17rCaptureFaultVdmLocked(Job);
    AgxwG17rHaltLocked(St, Result, AGXW_G17R_HALT_LOSE);
    (VOID)InterlockedExchange(&St->Lost, 1);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    AgxwG17rSchedulePersist(St, Job, Result);
}

/* Fix 1c/1d: check driver objects [StartIndex .. StartIndex + Count) of a slot's job;
 * re-assert once on a mismatch (or always, after a VidMm PDE change). A mapping
 * still wrong after that breaks the job: no later submit may reach the firmware. */
static BOOLEAN AgxwG17rObjectsSliceIntactLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                                USHORT Ddi, uint32_t Flags,
                                                uint32_t StartIndex, uint32_t Count)
{
    struct agxw_g17_vm_check check;
    struct agxw_g17_vm_object *objects =
        St->SharedObjects != NULL ? St->SharedObjects : Vm->Objects;
    uint64_t *checkPages = St->SharedCheckPages != NULL ? St->SharedCheckPages : Vm->CheckPages;
    struct ntasi_agx_uat_path_snapshot *checkJournal =
        St->SharedCheckJournal != NULL ? St->SharedCheckJournal : Vm->CheckJournal;
    int result;

    if (Vm->Mapper == NULL || objects == NULL || checkPages == NULL || checkJournal == NULL ||
        Vm->ObjectCount == 0u || Count == 0u || StartIndex >= Vm->ObjectCount ||
        StartIndex + Count > Vm->ObjectCount)
    {
        Vm->JobBroken = TRUE;
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PRIVATE_MAPPING_LOST,
                       STATUS_INVALID_DEVICE_STATE, AGXW_G17R_WHERE(Slot, Vm->Context, 0), 0);
        return FALSE;
    }
    if (St->TableFreeCount == 0u && St->TableCount >= 128u)
        AgxwG17rReclaimOrphanedTablesForProcessLocked(St, Vm->Process);
    result = agxw_g17_vm_objects_check(Vm->Mapper, objects + StartIndex, Count,
                                       &AgxwG17rObjectProt, checkPages, checkJournal,
                                       AGXW_G17R_OBJECT_PAGES, Flags, &check);
    if (check.reasserted != 0u && (Flags & AGXW_G17_VM_CHECK_REASSERT_ALWAYS) == 0u)
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_REASSERTED, check.reassert_status,
                       AGXW_G17R_WHERE(Slot, Vm->Context, 0),
                       ((ULONGLONG)check.reasserted << 32) | check.pages_checked);
    if (result == 0)
        return TRUE;
    Vm->JobBroken = TRUE;
    AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PRIVATE_MAPPING_LOST, result != 1 ? result : check.reassert_status,
                   AGXW_G17R_WHERE(Slot, Vm->Context, 0),
                   (check.first_bad_va & UINT64_C(0x3ffffffffff)) |
                       ((ULONGLONG)(check.mismatched > 0x3fffffu ? 0x3fffffu : check.mismatched)
                        << 42));
    return FALSE;
}

static BOOLEAN AgxwG17rObjectsIntactLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                          USHORT Ddi, uint32_t Flags)
{
    return AgxwG17rObjectsSliceIntactLocked(St, Vm, Slot, Ddi, Flags, 0u, Vm->ObjectCount);
}

/* The user objects agxw_agx3_job.c placed in the driver range, one per
 * map_pages call (user_object). When PrevCount > 0 and PrefixUnchanged != NULL,
 * checks whether [0 .. PrevCount) in Out still matches the newly collected prefix
 * byte-for-byte so target-cache growth only needs to verify the appended tail. */
static uint32_t AgxwG17rCollectObjectsPrefixCheck(PAGXW_ADAPTER Adapter,
                                                  struct agxw_g17_job *Job,
                                                  struct agxw_g17_vm_object *Out,
                                                  uint32_t Capacity,
                                                  uint32_t PrevCount,
                                                  BOOLEAN *PrefixUnchanged)
{
    const struct agxw_hardware_profile *profile = AgxwHardwareProfile(Adapter);
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    const struct agxw_g17_job_object **list;
    uint32_t count;
    BOOLEAN samePrefix = FALSE;

    if (PrefixUnchanged != NULL)
        *PrefixUnchanged = FALSE;
    if (st == NULL)
        return 0;
    list = st->CollectScratch;
    count = agxw_g17_job_collect_objects(Job, list, AGXW_G17R_OBJECTS);
    if (count == 0u || Capacity < count)
        return 0;
    /* Validate the complete census before copying any entry. */
    for (uint32_t i = 0; i < count; i++)
    {
        const struct agxw_g17_job_object *o = list[i];
        if (o->bytes / AGXW_G17R_PAGE > AGXW_G17R_OBJECT_PAGES ||
            !agxw_profile_in_driver_range(profile, o->va, o->bytes))
            return 0;
    }
    if (PrevCount != 0u && count >= PrevCount)
    {
        samePrefix = TRUE;
        for (uint32_t i = 0; i < PrevCount; i++)
        {
            if (Out[i].va != list[i]->va ||
                Out[i].physical != list[i]->memory.physical ||
                Out[i].pages != (uint32_t)(list[i]->bytes / AGXW_G17R_PAGE))
            {
                samePrefix = FALSE;
                break;
            }
        }
    }
    for (uint32_t i = 0; i < count; i++)
    {
        Out[i].va = list[i]->va;
        Out[i].physical = list[i]->memory.physical;
        Out[i].pages = (uint32_t)(list[i]->bytes / AGXW_G17R_PAGE);
        Out[i].reserved = 0;
    }
    if (PrefixUnchanged != NULL)
        *PrefixUnchanged = samePrefix;
    return count;
}

static uint32_t AgxwG17rCollectObjects(PAGXW_ADAPTER Adapter, struct agxw_g17_job *Job,
                                        struct agxw_g17_vm_object *Out, uint32_t Capacity)
{
    return AgxwG17rCollectObjectsPrefixCheck(Adapter, Job, Out, Capacity, 0u, NULL);
}

/* A7: the second JOB_OPEN entry, this open's use of the prewarmed pool
 * (hits, live allocations, their time; status = the prewarm's), then a pass
 * that backs the slots it took, for the next device's job. */
static VOID AgxwG17rRecordPool(AGXW_G17R_STATE *St, ULONG Where,
                               const AGXW_G17_POOL_COUNTERS *Before)
{
    AGXW_G17_POOL_COUNTERS after;

    AgxwG17SessionPoolCounters(St->Adapter, &after);
    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_JOB_POOL, after.PrewarmStatus, Where,
                   agxw_g17_ddi_pool_detail(after.Hits - Before->Hits, after.Live - Before->Live,
                                            after.LiveUs - Before->LiveUs));
    /* Item 50 shared context opens only one job per boot: skip refilling a
     * second ~77 MiB contiguous pool copy that will never be consumed. */
    if (after.Hits != Before->Hits && St->SharedContext == 0u)
        AgxwG17SessionPoolRefill(St->Adapter);
}

/* Fix 1a, then a 42/42 mapper over the VM's published root (once per VM; freed
 * cleanly on idle DestroyDevice or root move). Shared by open and hand-off. */
static NTSTATUS AgxwG17rVmMapperLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Where)
{
    static const struct ntasi_agx_uat_params geometry = {42, 42};
    struct agxw_kernel_uat_ops ops = {NULL,           AgxwG17rUatAllocate, AgxwG17rUatFree,
                                      AgxwG17rUatRead, AgxwG17rUatWrite,    AgxwG17rUatTlbi,
                                      AgxwG17rUatResolve};
    struct agxw_kernel_uat_page root0, root1;
    AGXW_G17R_MAPPER *wrapper;
    uint64_t rootCpu = 0;
    LONG reservation;
    int result;

    /* Fix 1a: driver objects go only into a VA space where dxgkrnl was told
     * the range is not the client's. */
    reservation = AgxwG17RenderProcessReservationLocked(St->Adapter, Vm->Process);
    if (St->RequireReservation && reservation != AGXW_G17_RESERVATION_OK)
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_RESERVATION,
                       STATUS_INVALID_DEVICE_STATE, Where, (ULONGLONG)(ULONG)reservation);
        return STATUS_INVALID_PARAMETER;
    }
    if (St->TableFreeCount == 0u && St->TableCount >= 128u)
        AgxwG17rReclaimOrphanedTablesForProcessLocked(St, Vm->Process);
    if (Vm->Mapper != NULL)
        return STATUS_SUCCESS;
    if (!AgxwResolveGpuCpuPageLocked(St->Adapter, Vm->Root, &rootCpu) || rootCpu == 0u)
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_VM_NOT_PUBLISHED,
                       STATUS_INVALID_ADDRESS, Where, Vm->Root);
        return STATUS_INVALID_PARAMETER;
    }
    wrapper = (AGXW_G17R_MAPPER *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  sizeof(*wrapper), AGXW_G17R_TAG);
    if (wrapper == NULL)
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_ALLOCATION,
                       STATUS_INSUFFICIENT_RESOURCES, Where, sizeof(*wrapper));
        return STATUS_INVALID_PARAMETER;
    }
    wrapper->State = St;
    wrapper->Process = Vm->Process;
    ops.context = wrapper;
    agxw_kernel_uat_init(&wrapper->Mapper, &ops);
    root0.physical_address = Vm->Root;
    root0.cpu_cookie = rootCpu;
    root0.platform_cookie = Vm->Root;
    root1.physical_address = Vm->EmptyRoot;
    root1.cpu_cookie = (uint64_t)(ULONG_PTR)Vm->EmptyRootCpu;
    root1.platform_cookie = Vm->EmptyRoot;
    /* Same window as the job core's own VM and the replay's device VM. */
    result = agxw_kernel_uat_configure_geometry(&wrapper->Mapper, &root0, &root1, AGXW_G17R_PAGE,
                                                (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                                &geometry);
    Vm->Mapper = &wrapper->Mapper;
    if (result != AGXW_KERNEL_UAT_OK)
    {
        Vm->JobBroken = TRUE;
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_JOB_OPEN_FAILED, result, Where,
                       Vm->Root);
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

/* Item 50 (H1-H6), DeviceLock held: hand off the single shared job and shared
 * TTBAT context slot (slot 5) from the outgoing VM to incoming VM `Slot`:
 *   1. Verify idle / agxw_g17_job_handoff_ready (H3: no work in flight).
 *   2. Ensure incoming VM's mapper & VA reservation before mutating TTBAT.
 *   3. Retract outgoing VM from TTBAT[SharedContext] + TLBI ASIDE1OS (H1/H2/H5).
 *   4. Alias/verify pools in incoming VM via agxw_g17_job_handoff (H4/H6:
 *      no scrub so firmware USC/PB ring counters stay intact; already-aliased
 *      identical pool pages accepted/adopted).
 *   5. Publish incoming VM root to TTBAT[SharedContext] + TLBI ASIDE1OS (H1/H2).
 * Sets *Lost = TRUE on hardware TTBAT retract/publish failure (terminal). */
static NTSTATUS AgxwG17rHandOffToVmLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                          USHORT Ddi, ULONG ContextId, BOOLEAN *Lost)
{
    struct agxw_g17_job *job = St->SharedJob;
    struct agxw_g17_job_vm jvm;
    ULONG where = AGXW_G17R_WHERE(Slot, Vm->Context, ContextId);
    LARGE_INTEGER frequency, start;
    uint64_t elapsedUs;
    NTSTATUS status;
    LONG switches;
    int result;

    if (Lost != NULL)
        *Lost = FALSE;
    if (job == NULL || !Vm->Assigned || !Vm->Published || Vm->Stale || Vm->JobBroken)
        return STATUS_INVALID_DEVICE_STATE;
    if (St->InflightSlot != 0u || !agxw_g17_job_handoff_ready(job))
        return STATUS_DEVICE_BUSY;
    status = AgxwG17rVmMapperLocked(St, Vm, where);
    if (!NT_SUCCESS(status))
        return status;
    {
        const BOOLEAN fastHandoff =
            Vm->PoolsAliased && Vm->ObjectsVerified &&
            St->SharedObjectCount != 0u &&
            Vm->VerifiedObjectCount == St->SharedObjectCount;

        /* Step 1 (H1, H2, H5): on the slow path that mutates UAT entries,
         * retract outgoing VM to EmptyRoot before rebind. On the verified fast
         * path (zero UAT mutations, GPU idle), replace_context switches TTBAT
         * directly in one hardware transaction + TLBI ASIDE1OS below. */
        if (!fastHandoff && St->ActiveSlot != 0u && St->ActiveSlot != Slot)
        {
            result = AgxwG17rRetractActiveLocked(St, Ddi, where);
            if (result != 0)
            {
                if (Lost != NULL)
                    *Lost = TRUE;
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
        }
        /* Step 2 (H4, H6): rebind/alias pools without scrubbing firmware counters. */
        jvm.mapper = Vm->Mapper;
        jvm.context = Vm->Context;
        jvm.ttb0 = Vm->Ttb[0];
        jvm.ttb1 = Vm->Ttb[1];
        start = KeQueryPerformanceCounter(&frequency);
        result = fastHandoff ? agxw_g17_job_handoff_fast(job, &jvm)
                             : agxw_g17_job_handoff(job, &jvm);
        elapsedUs = AgxwG17rElapsedUs(start, frequency);
        if (result != 0)
        {
            Vm->JobBroken = TRUE;
            Vm->ObjectsVerified = FALSE;
            Vm->VerifiedObjectCount = 0u;
            AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_HANDOFF, result, where, job->handoff_detail);
            return STATUS_INVALID_PARAMETER;
        }
        /* Transfer live job ownership pointer to incoming VM. */
        const BOOLEAN wasAliased = Vm->PoolsAliased;
        if (St->SharedJobOwner != 0u && St->SharedJobOwner != Slot &&
            St->SharedJobOwner < AGXW_VM_CONTEXT_COUNT)
            St->Vm[St->SharedJobOwner].Job = NULL;
        St->Vm[AGXW_VM_CONTEXT_COUNT].Job = NULL;
        St->SharedJobOwner = Slot;
        Vm->Job = job;
        Vm->PoolsAliased = TRUE;
        Vm->Ordinal = job->handoffs + 1u;
        Vm->FirstGeneration = job->generation;
        if (fastHandoff)
        {
            Vm->ObjectCount = St->SharedObjectCount;
            (VOID)InterlockedIncrement(&St->HandoffFastHits);
        }
        else
        {
            const uint32_t prevVerified =
                (wasAliased && Vm->VerifiedObjectCount != 0u &&
                 Vm->DriverPdeSnapValid && AgxwG17rDriverPdesIntactLocked(St, Vm))
                    ? Vm->VerifiedObjectCount
                    : 0u;
            BOOLEAN prefixUnchanged = FALSE;
            Vm->ObjectCount = AgxwG17rCollectObjectsPrefixCheck(
                St->Adapter, job, St->SharedObjects, AGXW_G17R_OBJECTS,
                prevVerified, &prefixUnchanged);
            /* Verify newly aliased driver objects (or the full census on first
             * bind / PDE mutation) in the incoming VM BEFORE publishing its
             * root into hardware TTBAT (keeps TTBAT on EmptyRoot on failure). */
            if (prefixUnchanged && Vm->ObjectCount > prevVerified)
            {
                if (!AgxwG17rObjectsSliceIntactLocked(St, Vm, Slot, Ddi, 0u,
                                                     prevVerified, Vm->ObjectCount - prevVerified))
                    return STATUS_INVALID_PARAMETER;
            }
            else if (!(prefixUnchanged && Vm->ObjectCount == prevVerified))
            {
                (VOID)InterlockedIncrement(&St->ObjectsCheckFull);
                if (!AgxwG17rObjectsIntactLocked(St, Vm, Slot, Ddi, 0u))
                    return STATUS_INVALID_PARAMETER;
            }
            Vm->ObjectsVerified = TRUE;
            Vm->VerifiedObjectCount = Vm->ObjectCount;
            St->SharedObjectCount = Vm->ObjectCount;
            AgxwG17rCaptureDriverPdesLocked(St, Vm);
        }
    }
    /* Step 3 (H1, H2): publish incoming VM root + TLBI ASIDE1OS. */
    result = AgxwG17rPublishActiveLocked(St, Slot, Ddi, where);
    if (result != 0)
    {
        if (Lost != NULL)
            *Lost = TRUE;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    switches = InterlockedIncrement(&St->HandOffSwitches);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    /* Sample high-frequency hand-offs: first 16 then powers of two so 60 FPS
     * multi-process switching does not flood the 64-entry journal ring. */
    if (switches <= AGXW_G17R_HANDOFF_JOURNAL || (switches & (switches - 1)) == 0)
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_HANDOFF, STATUS_SUCCESS, where,
                       ((ULONGLONG)Vm->ObjectCount << 48) |
                           ((ULONGLONG)(job->handoffs & 0xffffu) << 32) |
                           (elapsedUs & 0xffffffffu));
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwG17rOpenJob(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, uint32_t VmId,
                                PAGXW_CONTEXT Context,
                                const struct ntasi_kmd_uapi_cmd_header *Header,
                                const uint8_t *Payload, uint32_t Bytes,
                                const struct agxw_g17_render_resource_plan *RenderResourcePlan,
                                UINT Fence)
{
    AGXW_G17_POOL_COUNTERS pool;
    struct agxw_g17_job_vm jvm;
    struct agxw_g17_job *job;
    ULONG where = AGXW_G17R_WHERE(VmId, Vm->Context, Context->ContextId);
    LARGE_INTEGER frequency, start;
    uint64_t elapsedUs;
    NTSTATUS status;
    int result;

    status = AgxwG17rVmMapperLocked(St, Vm, where);
    if (!NT_SUCCESS(status))
        return status;
    /* Item 50: publish this VM's root into hardware TTBAT[SharedContext]
     * before agxw_g17_job_open (which checks ttbat_names_vm and installs queues). */
    if (St->SharedContext != 0u)
    {
        if (St->ActiveSlot != 0u && St->ActiveSlot != VmId)
        {
            result = AgxwG17rRetractActiveLocked(St, AGXW_G17_DDI_JOB_OPEN, where);
            if (result != 0)
            {
                AgxwG17rLose(St, NULL, result);
                AgxwG17rDropOutstanding(St);
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
        }
        result = AgxwG17rPublishActiveLocked(St, VmId, AGXW_G17_DDI_JOB_OPEN, where);
        if (result != 0)
        {
            AgxwG17rLose(St, NULL, result);
            AgxwG17rDropOutstanding(St);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    job = (struct agxw_g17_job *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*job),
                                                 AGXW_G17R_TAG);
    if (St->SharedContext != 0u)
    {
        if (St->PendingQueue == NULL)
            St->PendingQueue = (AGXW_G17R_PENDING_SUBMIT *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED,
                AGXW_G17R_PENDING_GLOBAL * sizeof(AGXW_G17R_PENDING_SUBMIT), AGXW_G17R_TAG);
        if (St->SharedObjects == NULL)
            St->SharedObjects = (struct agxw_g17_vm_object *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, AGXW_G17R_OBJECTS * sizeof(struct agxw_g17_vm_object),
                AGXW_G17R_TAG);
        if (St->SharedCheckPages == NULL)
            St->SharedCheckPages = (uint64_t *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, AGXW_G17R_OBJECT_PAGES * sizeof(uint64_t), AGXW_G17R_TAG);
        if (St->SharedCheckJournal == NULL)
            St->SharedCheckJournal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED,
                AGXW_G17R_OBJECT_PAGES * sizeof(struct ntasi_agx_uat_path_snapshot), AGXW_G17R_TAG);
        if (job == NULL || St->PendingQueue == NULL || St->SharedObjects == NULL ||
            St->SharedCheckPages == NULL || St->SharedCheckJournal == NULL)
        {
            if (job != NULL)
                ExFreePoolWithTag(job, AGXW_G17R_TAG);
            AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_ALLOCATION,
                           STATUS_INSUFFICIENT_RESOURCES, where, sizeof(*job));
            return STATUS_INVALID_PARAMETER;
        }
    }
    else
    {
        Vm->Pending = (AGXW_G17R_PENDING_SUBMIT *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, AGXW_G17R_PENDING * sizeof(AGXW_G17R_PENDING_SUBMIT),
            AGXW_G17R_TAG);
        Vm->Objects = (struct agxw_g17_vm_object *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, AGXW_G17R_OBJECTS * sizeof(struct agxw_g17_vm_object),
            AGXW_G17R_TAG);
        Vm->CheckPages = (uint64_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, AGXW_G17R_OBJECT_PAGES * sizeof(uint64_t), AGXW_G17R_TAG);
        Vm->CheckJournal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            AGXW_G17R_OBJECT_PAGES * sizeof(struct ntasi_agx_uat_path_snapshot), AGXW_G17R_TAG);
        if (job == NULL || Vm->Pending == NULL || Vm->Objects == NULL || Vm->CheckPages == NULL ||
            Vm->CheckJournal == NULL)
        {
            if (job != NULL)
                ExFreePoolWithTag(job, AGXW_G17R_TAG);
            if (Vm->Pending != NULL)
                ExFreePoolWithTag(Vm->Pending, AGXW_G17R_TAG);
            if (Vm->Objects != NULL)
                ExFreePoolWithTag(Vm->Objects, AGXW_G17R_TAG);
            if (Vm->CheckPages != NULL)
                ExFreePoolWithTag(Vm->CheckPages, AGXW_G17R_TAG);
            if (Vm->CheckJournal != NULL)
                ExFreePoolWithTag(Vm->CheckJournal, AGXW_G17R_TAG);
            Vm->Pending = NULL;
            Vm->Objects = NULL;
            Vm->CheckPages = NULL;
            Vm->CheckJournal = NULL;
            AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_ALLOCATION,
                           STATUS_INSUFFICIENT_RESOURCES, where, sizeof(*job));
            return STATUS_INVALID_PARAMETER;
        }
    }
    jvm.mapper = Vm->Mapper;
    jvm.context = Vm->Context;
    jvm.ttb0 = Vm->Ttb[0];
    jvm.ttb1 = Vm->Ttb[1];
    AgxwG17SessionPoolCounters(St->Adapter, &pool);
    start = KeQueryPerformanceCounter(&frequency);
    result = Header->cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE
                 ? agxw_g17_job_open_compute(job, St->Boot, &St->JobOps, St->GfxData, &jvm, Payload, Bytes)
                 : agxw_g17_job_open_ex(job, St->Boot, &St->JobOps, St->GfxData, &jvm, Payload, Bytes,
                                        RenderResourcePlan);
    elapsedUs = AgxwG17rElapsedUs(start, frequency);
    Vm->Job = job; /* temporarily attached for refusal evidence; cleared below if unpublished */
    if (result != 0)
    {
        Vm->JobBroken = TRUE;
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_JOB_OPEN_FAILED, result,
                       where,
                       ((ULONGLONG)job->trace.failed_stage << 56) |
                           ((ULONGLONG)(job->trace.detail & 0xffffffu) << 32) |
                           (elapsedUs & 0xffffffffu));
        /* 0.19.18.0 C7: a first command the check refused is evidence too. */
        AgxwG17rNoteRefusal(St, Vm, VmId, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REFUSAL_SITE_OPEN, Header,
                            Payload, Bytes, Fence, Context->ContextId);
        AgxwG17rRecordPool(St, where, &pool);
        if (job->published || job->faulted || St->Boot->faulted)
        {
            if (St->SharedContext != 0u)
            {
                St->SharedJob = job;
                St->SharedJobOwner = VmId;
            }
            AgxwG17rLose(St, job, result);
            AgxwG17rDropOutstanding(St);
        }
        else
        {
            if (St->SharedContext != 0u)
                Vm->Job = NULL; /* nothing published: SharedJob stays NULL for other VMs */
            AgxwG17rSchedulePersist(St, job, result);
        }
        return STATUS_INVALID_PARAMETER;
    }
    if (job->published)
        St->PublishedJobSeen = TRUE; /* boot 2, L8: from here a refused open's trace is never persisted */
    if (St->SharedContext != 0u)
    {
        St->SharedJob = job;
        St->SharedJobOwner = VmId;
        St->Vm[AGXW_VM_CONTEXT_COUNT].Job = NULL;
        Vm->PoolsAliased = TRUE;
        Vm->ObjectCount =
            AgxwG17rCollectObjects(St->Adapter, job, St->SharedObjects, AGXW_G17R_OBJECTS);
    }
    else
    {
        Vm->ObjectCount = AgxwG17rCollectObjects(St->Adapter, job, Vm->Objects, AGXW_G17R_OBJECTS);
    }
    Vm->Ordinal = 1u;
    Vm->FirstGeneration = 0u;
    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_OK, STATUS_SUCCESS, where,
                   ((ULONGLONG)Vm->ObjectCount << 48) |
                       ((ULONGLONG)(job->trace.allocations & 0xffffu) << 32) |
                       (elapsedUs & 0xffffffffu));
    AgxwG17rRecordBinding(St, AGXW_G17_DDI_JOB_OPEN, Vm, where);
    AgxwG17rRecordPool(St, where, &pool);
    /* The job core verified every leaf it wrote; this proves the km object
     * list matches what it mapped before anything depends on it. */
    (VOID)InterlockedIncrement(&St->ObjectsCheckFull);
    if (!AgxwG17rObjectsIntactLocked(St, Vm, VmId, AGXW_G17_DDI_JOB_OPEN, 0u))
        return STATUS_INVALID_PARAMETER;
    Vm->ObjectsVerified = TRUE;
    Vm->VerifiedObjectCount = Vm->ObjectCount;
    if (St->SharedContext != 0u)
        St->SharedObjectCount = Vm->ObjectCount;
    AgxwG17rCaptureDriverPdesLocked(St, Vm);
    return STATUS_SUCCESS;
}

/* Publish one generation, render or compute by the header's type (F73: the
 * pending queue keeps the header). Returns STATUS_SUCCESS, a refusal
 * (nothing written; a compute's ENOTSUPP class is STATUS_NOT_SUPPORTED), or
 * a terminal failure (the session faulted; *Lost set). `Header` and
 * `ContextId` are the command's, for routing and refusal evidence. */
static NTSTATUS AgxwG17rPublish(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                const struct ntasi_kmd_uapi_cmd_header *Header,
                                const AGXW_G17R_CMD_ATTACH *Attach,
                                const void *Payload, uint32_t Bytes,
                                const struct agxw_g17_compute_resource_plan *ComputeResourcePlan,
                                const struct agxw_g17_render_resource_plan *RenderResourcePlan,
                                UINT Fence, ULONG ContextId,
                                AGXW_PRIMARY_WRITE_SET *PrimaryWrites,
                                BOOLEAN SkipPrimaryRevalidate,
                                BOOLEAN FinalInSubmit,
                                BOOLEAN *Lost)
{
    ULONG where = AGXW_G17R_WHERE(Slot, Vm->Context, 0);
    const BOOLEAN compute = Header != NULL && Header->cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE;
    LARGE_INTEGER prepFreq = {0};
    LARGE_INTEGER prepStart = {0};
    BOOLEAN trackGeomSwitch = FALSE;
    uint32_t prevWidth = 0u, prevHeight = 0u;
    uint16_t prevLayers = 0u;
    uint64_t prevUtile = 0u;
    int result;

    *Lost = FALSE;
    if (Vm->Redirected || Vm->Stale || Vm->JobBroken)
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT,
                       Vm->Stale ? AGXW_G17_REASON_ROOT_STALE : AGXW_G17_REASON_JOB_OPEN_FAILED,
                       STATUS_INVALID_DEVICE_STATE, where, Fence);
        return STATUS_INVALID_PARAMETER;
    }
    /* Fix 1d: every driver object, every page, PA and permission — skipped on
     * steady-state submits when already verified intact with zero intervening
     * VidMm root/PDE mutations on this VM. */
    if (!Vm->ObjectsVerified || Vm->VerifiedObjectCount != Vm->ObjectCount || Vm->ObjectCount == 0u)
    {
        (VOID)InterlockedIncrement(&St->ObjectsCheckFull);
        if (!AgxwG17rObjectsIntactLocked(St, Vm, Slot, AGXW_G17_DDI_JOB_SUBMIT,
                                         AGXW_G17_VM_CHECK_REASSERT_ON_MISMATCH))
            return STATUS_INVALID_PARAMETER;
        Vm->ObjectsVerified = TRUE;
        Vm->VerifiedObjectCount = Vm->ObjectCount;
        if (St->SharedContext != 0u)
            St->SharedObjectCount = Vm->ObjectCount;
        AgxwG17rCaptureDriverPdesLocked(St, Vm);
    }
    else
    {
        (VOID)InterlockedIncrement(&St->ObjectsCheckSkipped);
    }
    if (!SkipPrimaryRevalidate)
    {
        NTSTATUS status = AgxwPrimaryWritesValidateLocked(St->Adapter, PrimaryWrites, TRUE);
        if (!NT_SUCCESS(status)) return status;
    }
    if (!compute)
    {
        const BOOLEAN hadGraphics = Vm->Job->graphics_ready;
        const uint32_t prevGen = Vm->Job->generation;
        const uint32_t retainedTargets = Vm->Job->retired_target_count;
        const uint32_t cachedTargets = Vm->Job->target_cache_count;
        LARGE_INTEGER tgtFreq = {0};
        LARGE_INTEGER tgtStart = KeQueryPerformanceCounter(&tgtFreq);
        LARGE_INTEGER tgtEnd;
        trackGeomSwitch = hadGraphics && prevGen != 0u;
        prevWidth = Vm->Job->parameters.width;
        prevHeight = Vm->Job->parameters.height;
        prevLayers = Vm->Job->parameters.layers;
        prevUtile = Vm->Job->parameters.utile_config;
        result = agxw_g17_job_prepare_graphics_ex(Vm->Job, Payload, Bytes, RenderResourcePlan);
        if (result != 0)
            goto completed;
        tgtEnd = KeQueryPerformanceCounter(NULL);
        if (tgtFreq.QuadPart > 0 && tgtEnd.QuadPart > tgtStart.QuadPart)
        {
            LONG64 tgtUs = ((tgtEnd.QuadPart - tgtStart.QuadPart) * 1000000ll) / tgtFreq.QuadPart;
            (VOID)InterlockedIncrement64(&St->PrepTargetCount);
            (VOID)InterlockedExchangeAdd64(&St->PrepTargetTotalUs, tgtUs);
        }
        /* New graphics state, target-cache slot allocation, or target growth
         * adds mappings. Verify only the newly appended objects on the active
         * VM when the previously verified prefix is unchanged (avoiding ~77 MiB
         * full UAT re-walks during Start Menu / shell surface creation), and
         * invalidate other VMs' verified flags so their next hand-off aliases
         * the new objects. */
        if (!hadGraphics || retainedTargets != Vm->Job->retired_target_count ||
            cachedTargets != Vm->Job->target_cache_count)
        {
            struct agxw_g17_vm_object *objs =
                St->SharedObjects != NULL ? St->SharedObjects : Vm->Objects;
            const uint32_t prevCount =
                (Vm->ObjectsVerified && Vm->VerifiedObjectCount == Vm->ObjectCount)
                    ? Vm->ObjectCount
                    : 0u;
            BOOLEAN prefixUnchanged = FALSE;
            uint32_t newCount = AgxwG17rCollectObjectsPrefixCheck(
                St->Adapter, Vm->Job, objs, AGXW_G17R_OBJECTS, prevCount, &prefixUnchanged);
            for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
            {
                if (v == Slot)
                    continue;
                St->Vm[v].ObjectsVerified = FALSE;
                if (!prefixUnchanged)
                {
                    St->Vm[v].VerifiedObjectCount = 0u;
                    St->Vm[v].DriverPdeSnapValid = FALSE;
                }
            }
            Vm->ObjectCount = newCount;
            if (prefixUnchanged && newCount > prevCount)
            {
                if (!AgxwG17rObjectsSliceIntactLocked(St, Vm, Slot, AGXW_G17_DDI_JOB_SUBMIT, 0u,
                                                     prevCount, newCount - prevCount))
                {
                    *Lost = TRUE;
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
            }
            else if (!(prefixUnchanged && newCount == prevCount))
            {
                (VOID)InterlockedIncrement(&St->ObjectsCheckFull);
                if (!AgxwG17rObjectsIntactLocked(St, Vm, Slot, AGXW_G17_DDI_JOB_SUBMIT, 0u))
                {
                    *Lost = TRUE;
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
            }
            Vm->ObjectsVerified = TRUE;
            Vm->VerifiedObjectCount = Vm->ObjectCount;
            if (St->SharedContext != 0u)
                St->SharedObjectCount = Vm->ObjectCount;
            AgxwG17rCaptureDriverPdesLocked(St, Vm);
        }
    }
    /* 0.48.0.0: publish active host effort floor (Region C effort: 0xe4 on 25G76,
     * 0xe8 on 26B123) capped by fanless SMC thermal guard before ringing the
     * firmware doorbell so GFX1 boosts from 338 MHz P1 up to 1578 MHz P12 under load. */
    if (St->BoostEffort != 0u && St->Boot != NULL)
    {
        ULONG cap = (ULONG)InterlockedCompareExchange(&St->ThermalEffortCap, 0, 0);
        ULONG eff = St->BoostEffort;
        if (cap < eff)
            eff = cap;
        (VOID)agxw_g17_boot_set_effort(St->Boot, eff);
    }
    (VOID)InterlockedExchange64(&St->LastWorkTime, (LONG64)KeQueryInterruptTime());
    prepStart = KeQueryPerformanceCounter(&prepFreq);
    /* J715: the command's attachment lists, for this submit only. */
    if (Attach != NULL)
    {
        const struct ntasi_kmd_uapi_attachment *list = Attach->List;
        result = compute ? agxw_g17_job_set_attachments(Vm->Job, NULL, 0u, NULL, 0u, list,
                                                        Attach->Compute)
                         : agxw_g17_job_set_attachments(Vm->Job, list, Attach->Vertex,
                                                        list + Attach->Vertex,
                                                        Attach->Fragment, NULL, 0u);
        if (result != 0)
            goto completed;
    }
    result = compute ? agxw_g17_job_submit_compute_ex(Vm->Job, Payload, Bytes,
                                                      ComputeResourcePlan, Fence)
                     : agxw_g17_job_submit_ex(Vm->Job, Payload, Bytes, RenderResourcePlan,
                                              Fence, NULL);
completed:
    if (result == 0)
    {
        LARGE_INTEGER doorbellQpc = KeQueryPerformanceCounter(NULL);
        const uint32_t submittedGen =
            compute ? Vm->Job->compute_submitted_generation : Vm->Job->submitted_generation;
        const LONGLONG fragQpc =
            (!compute && Vm->InflightCount == 0u &&
             Vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_TA)
                ? 0
                : doorbellQpc.QuadPart;
        if (trackGeomSwitch &&
            (prevWidth != Vm->Job->parameters.width ||
             prevHeight != Vm->Job->parameters.height ||
             prevLayers != Vm->Job->parameters.layers ||
             prevUtile != Vm->Job->parameters.utile_config))
            (VOID)InterlockedIncrement(&St->TargetGeomSwitches);
        if (!compute)
        {
            (VOID)InterlockedExchange(&St->TargetCacheHits,
                                      Vm->Job->target_cache_hits > (uint64_t)MAXLONG
                                          ? MAXLONG
                                          : (LONG)Vm->Job->target_cache_hits);
            (VOID)InterlockedExchange(&St->TargetCacheMisses,
                                      Vm->Job->target_cache_misses > (uint64_t)MAXLONG
                                          ? MAXLONG
                                          : (LONG)Vm->Job->target_cache_misses);
        }
        if (prepFreq.QuadPart > 0 && doorbellQpc.QuadPart > prepStart.QuadPart)
        {
            LONG64 prepUs = ((doorbellQpc.QuadPart - prepStart.QuadPart) * 1000000ll) / prepFreq.QuadPart;
            (VOID)InterlockedIncrement64(&St->PrepCount);
            (VOID)InterlockedExchangeAdd64(&St->PrepTotalUs, prepUs);
        }
        AgxwPrimaryWritesPublishedLocked(PrimaryWrites);
        AgxwG17rVmPushInflight(Vm, Fence, submittedGen, compute, FinalInSubmit,
                               doorbellQpc.QuadPart, fragQpc, PrimaryWrites);
        if (St->SharedContext != 0u)
            St->InflightSlot = Slot;
        /* Inline fast TA->Fragment handoff: poll briefly (AgxwTaInlineUs,
         * default 80 us) only when this is the final command of the submit and
         * nothing is queued behind it, so multi-command submits immediately
         * pipeline subsequent passes onto the hardware ring without stalling. */
        if (FinalInSubmit && !compute && Vm->InflightCount == 1u &&
            Vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_TA &&
            St->PendingCount == 0u && Vm->PendingCount == 0u &&
            St->TaInlineMaxUs >= 5u)
        {
            const ULONG maxSteps = St->TaInlineMaxUs / 5u;
            for (ULONG taStep = 0u; taStep < maxSteps; taStep++)
            {
                uint64_t inlineTag = 0u;
                int svc;

                KeStallExecutionProcessor(5u);
                svc = agxw_g17_job_service(Vm->Job, &inlineTag);
                if (svc < 0)
                {
                    Vm->InflightSlots[Vm->InflightHead].PrimaryWrites = NULL;
                    AgxwG17rVmPopInflight(Vm);
                    if (St->InflightSlot == Slot && Vm->InflightCount == 0u)
                        St->InflightSlot = 0u;
                    Vm->JobBroken = TRUE;
                    (VOID)KeSetEvent(&St->WorkRetiredEvent, IO_NO_INCREMENT, FALSE);
                    AgxwG17rSyncFastPollLocked(St);
                    *Lost = TRUE;
                    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_JOB_FAULTED,
                                   svc, where,
                                   ((ULONGLONG)Vm->Job->trace.failed_stage << 32) | Fence);
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
                if (Vm->Job->inflight_phase != AGXW_G17_JOB_PHASE_TA)
                {
                    LARGE_INTEGER taDoneQpc = KeQueryPerformanceCounter(NULL);
                    AGXW_G17R_INFLIGHT_SLOT *headSlot = &Vm->InflightSlots[Vm->InflightHead];
                    const struct agxw_g17_job_generation *genRec =
                        agxw_g17_job_generation_record(Vm->Job, submittedGen);
                    uint64_t hwTaDelta = AgxwG17rReadHwTimestampDelta(
                        Vm->Job, submittedGen, FALSE, genRec != NULL ? genRec->split_ta_end : 0u);
                    if (hwTaDelta != 0u)
                    {
                        (VOID)InterlockedIncrement64(&St->HwTaCount);
                        (VOID)InterlockedExchangeAdd64(&St->HwTaTotalTicks, (LONG64)hwTaDelta);
                    }
                    if (prepFreq.QuadPart > 0 && taDoneQpc.QuadPart > doorbellQpc.QuadPart)
                    {
                        LONG64 taUs = ((taDoneQpc.QuadPart - doorbellQpc.QuadPart) * 1000000ll) /
                                      prepFreq.QuadPart;
                        (VOID)InterlockedIncrement64(&St->TaCount);
                        (VOID)InterlockedExchangeAdd64(&St->TaTotalUs, taUs);
                    }
                    headSlot->SplitTaRecorded = TRUE;
                    headSlot->FragQpc = taDoneQpc.QuadPart;
                    AgxwG17rVmSyncHead(Vm);
                    (VOID)InterlockedIncrement(&St->TaInlineHits);
                    break;
                }
            }
            if (Vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_TA)
                (VOID)InterlockedIncrement(&St->TaInlineMisses);
        }
        AgxwG17rSyncFastPollLocked(St);
        if (Vm->Submits++ == 0u)
        {
            Vm->JournaledFence = Fence; /* A9: its first service pass is journaled */
            AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                           where, ((ULONGLONG)Vm->Job->generation << 32) | Fence);
        }
        if (!compute)
            AgxwG17rNoteTib(St, Vm, Slot);
        return STATUS_SUCCESS;
    }
    if (Vm->Job->faulted || St->Boot->faulted)
    {
        *Lost = TRUE;
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_JOB_FAULTED, result, where,
                       ((ULONGLONG)Vm->Job->trace.failed_stage << 32) | Fence);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT,
                   compute ? AGXW_G17_REASON_COMPUTE_REFUSED : AGXW_G17_REASON_JOB_SUBMIT_REFUSED,
                   result, where, ((ULONGLONG)Vm->Job->generation << 32) | Fence);
    /* 0.19.18.0: what the command check found, and the command itself. */
    AgxwG17rNoteRefusal(St, Vm, Slot, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REFUSAL_SITE_SUBMIT, Header,
                        Payload, Bytes, Fence, ContextId);
    /* F76: ENOTSUPP (Mesa drops the batch) apart from everything else. */
    return compute && result == AGXW_G17_JOB_ERR_UNSUPPORTED ? STATUS_NOT_SUPPORTED
                                                             : STATUS_INVALID_PARAMETER;
}

/* Boot 2, M3's call (b) (integration/j813-paging-model/FAILURE-MODES-boot2-
 * fence.md W6-W10), DeviceLock held, non-blocking: TRUE while any VM bound to
 * Process, live or retained, may still have the GPU use its memory: a
 * generation in flight or queued, a job whose last retirement
 * agxw_g17_job_retirement_proven cannot prove, a faulted job, a broken VM, or
 * any job of a lost session. FALSE without a session or a process. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderProcessInflightLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    BOOLEAN lost;
    ULONG v;

    if (st == NULL || Process == NULL)
        return FALSE;
    lost = InterlockedCompareExchange(&st->Lost, 0, 0) != 0;
    for (v = 1; v < AGXW_G17R_SLOTS; v++)
    {
        AGXW_G17R_VM *vm = &st->Vm[v];

        if (vm->Process != Process || (!vm->Assigned && !vm->Retained))
            continue;
        if (vm->Inflight || vm->PendingCount != 0u || vm->JobBroken)
            return TRUE;
        if (vm->Job != NULL &&
            (lost || vm->Job->faulted || !agxw_g17_job_retirement_proven(vm->Job)))
            return TRUE;
    }
    return FALSE;
}

/* DeviceLock held (AgxwDestroyProcess): reclaim all UAT tables owned by a
 * destroyed process once zero assigned/retained/active/inflight VMs remain. */
_Use_decl_annotations_
VOID AgxwG17RenderDestroyProcessLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || st->Tables == NULL || Process == NULL ||
        InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
        return;
    if (st->ActiveSlot != 0u && st->ActiveSlot < AGXW_G17R_SLOTS &&
        st->Vm[st->ActiveSlot].Process == Process)
        return;
    if (st->InflightSlot != 0u && st->InflightSlot < AGXW_G17R_SLOTS &&
        st->Vm[st->InflightSlot].Process == Process)
        return;
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        if ((st->Vm[v].Assigned || st->Vm[v].Retained) && st->Vm[v].Process == Process)
            return;
    }
    for (ULONG i = 0u; i < st->TableCount; i++)
    {
        if (!st->Tables[i].Free && st->Tables[i].OwnerProcess == Process)
        {
            st->Tables[i].Free = TRUE;
            st->Tables[i].OwnerProcess = NULL;
            st->Tables[i].Reachable = FALSE;
            st->TableFreeCount++;
            st->TableFreeTlbiNeeded = TRUE;
        }
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderPrepareIdleWaitLocked(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st != NULL)
        (VOID)KeClearEvent(&st->WorkRetiredEvent);
}

_Use_decl_annotations_
VOID AgxwG17RenderWaitIdleEvent(PAGXW_ADAPTER Adapter, LONGLONG Timeout100ns)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LARGE_INTEGER due;

    due.QuadPart = Timeout100ns < 0 ? Timeout100ns : -10000ll;
    if (st != NULL)
        (VOID)KeWaitForSingleObject(&st->WorkRetiredEvent, Executive, KernelMode, FALSE, &due);
    else
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &due);
}

BOOLEAN AgxwG17RenderVmBusyLocked(PAGXW_ADAPTER Adapter, uint32_t VmId)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || VmId == 0u || VmId >= AGXW_G17R_SLOTS)
        return FALSE;
    return (st->Vm[VmId].Inflight || st->Vm[VmId].PendingCount != 0u) ? TRUE : FALSE;
}

LONG AgxwG17RenderGpuTempDeciC(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG gpuDc, dieDc;

    if (st == NULL)
        return 0;
    AgxwG17rQueueSmcThermal(st);
    gpuDc = InterlockedCompareExchange(&st->GpuTempDeciC, 0, 0);
    if (gpuDc > 0)
        return gpuDc;
    /* Some SoCs (e.g. T6031 / Mac15,9) do not populate SMC Tg04 while TVD0
     * carries the live SoC/GPU virtual die temperature. */
    dieDc = InterlockedCompareExchange(&st->DieTempDeciC, 0, 0);
    return dieDc > 0 ? dieDc : 0;
}

ULONG AgxwG17RenderSmcFanRpm(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG rpm;

    if (st == NULL)
        return 0u;
    AgxwG17rQueueSmcThermal(st);
    rpm = InterlockedCompareExchange(&st->SmcFanRpm, 0, 0);
    return rpm > 0 ? (ULONG)rpm : 0u;
}

ULONG AgxwG17RenderSmcMaxFanRpm(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG rpm;

    if (st == NULL)
        return 0u;
    rpm = InterlockedCompareExchange(&st->SmcMaxFanRpm, 0, 0);
    return rpm > 0 ? (ULONG)rpm : 0u;
}

ULONG AgxwG17RenderSmcPowerDeciW(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG dw;

    if (st == NULL)
        return 0u;
    dw = InterlockedCompareExchange(&st->SmcPowerDeciW, 0, 0);
    return dw > 0 ? (ULONG)dw : 0u;
}

/* Boot 2, M3's call (a) (FAILURE-MODES-boot2-fence.md W1-W5): an accepted
 * submit of Vm, queued or published: its process is walked from now on.
 * DeviceLock held. */
static VOID AgxwG17rNoteWalkedLocked(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm)
{
    ULONG i;

    if (Vm->Context != 0u && Vm->Context < 64u)
        St->ContextsWalked |= UINT64_C(1) << Vm->Context; /* M3 (c) */
    if (Vm->Process == NULL || St->WalkedProcessOverflow)
        return;
    for (i = 0; i < St->WalkedProcessCount; i++)
        if (St->WalkedProcesses[i] == Vm->Process)
            return;
    if (St->WalkedProcessCount < AGXW_G17R_WALKED_PROCESSES)
        St->WalkedProcesses[St->WalkedProcessCount++] = Vm->Process;
    else
        St->WalkedProcessOverflow = TRUE;
}

/* M3's call (a), DeviceLock held, non-blocking: TRUE once any VM ever bound
 * to Process had an accepted G17 submit, until reboot (DestroyDevice and a
 * loss included). Past the table, every process. FALSE without a session or
 * a process: nothing can walk. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderProcessWalkedLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG i;

    if (st == NULL || Process == NULL)
        return FALSE;
    if (st->WalkedProcessOverflow)
        return TRUE;
    for (i = 0; i < st->WalkedProcessCount; i++)
        if (st->WalkedProcesses[i] == Process)
            return TRUE;
    return FALSE;
}

_Use_decl_annotations_
NTSTATUS AgxwG17RenderSubmitLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context,
                                   uint32_t VmId, const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                   const struct agxw_submit_private *Private, uint32_t PrivateBytes,
                                   UINT SubmissionFenceId, BOOLEAN *ArmPoll,
                                   BOOLEAN *WakeTaWatch)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    struct agxw_g17_compute_resource_plan curComputePlan;
    struct agxw_g17_render_resource_plan curRenderPlan;
    AGXW_G17R_VM *vm;
    uint32_t cmdOffset = 0u;
    uint32_t cmdCount = 0u;
    uint32_t vdmCount = 0u;
    uint32_t cdmCount = 0u;
    BOOLEAN haveComputePlan = FALSE, computePlanPending = FALSE;
    BOOLEAN haveRenderPlan = FALSE, renderPlanPending = FALSE;
    ULONG where;
    BOOLEAN first = FALSE, lost = FALSE;
    BOOLEAN busyQueue = FALSE;
    BOOLEAN publishedAny = FALSE, finalPublished = FALSE, queuedAny = FALSE;
    NTSTATUS status;
    AGXW_PRIMARY_WRITE_SET *primaryWrites = NULL;

    RtlZeroMemory(&curComputePlan, sizeof(curComputePlan));
    RtlZeroMemory(&curRenderPlan, sizeof(curRenderPlan));
    if (ArmPoll != NULL)
        *ArmPoll = FALSE;
    if (WakeTaWatch != NULL)
        *WakeTaWatch = FALSE;
    if (st == NULL || Context == NULL || Cmdbuf == NULL || ArmPoll == NULL || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_INVALID_DEVICE_STATE;
    /* Stage E (FULL-NO-PRODUCER-FAILURES.md FP15): in the no-GPU-producer
     * state every submit stops here, before any job open, rebind, compute
     * check, write set or publish below. */
    status = AgxwUnifiedNoProducerRefuse(Adapter, Cmdbuf, CmdbufSize, Private, PrivateBytes,
                                      SubmissionFenceId);
    if (!NT_SUCCESS(status))
        return status;
    vm = &st->Vm[VmId];
    where = AGXW_G17R_WHERE(VmId, vm->Context, Context->ContextId);
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR, where, SubmissionFenceId);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    /* Parse 1..AGXW_G17R_MAX_COMMANDS hardware RENDER/COMPUTE commands, each
     * optionally preceded by DRM_ASAHI_SET_RENDER_RESOURCES or
     * DRM_ASAHI_SET_COMPUTE_RESOURCES software commands describing per-program
     * USC storage demand. */
    if (CmdbufSize < sizeof(struct ntasi_kmd_uapi_cmd_header))
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                       STATUS_INVALID_PARAMETER, where, CmdbufSize);
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(st->CurAttachCount, sizeof(st->CurAttachCount));
    while (cmdOffset < CmdbufSize)
    {
        struct ntasi_kmd_uapi_cmd_header header;
        if ((uint64_t)cmdOffset + sizeof(header) > (uint64_t)CmdbufSize)
        {
            AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                           STATUS_INVALID_PARAMETER, where,
                           cmdOffset | ((ULONGLONG)CmdbufSize << 32));
            return STATUS_INVALID_PARAMETER;
        }
        RtlCopyMemory(&header, Cmdbuf + cmdOffset, sizeof(header));
        if (header.cmd_type == AGXW_G17_UAPI_CMD_SET_RENDER_RESOURCES)
        {
            const uint32_t resBytes = header.size;
            int planErr;
            if (agxw_g17_single_command_barriers(header.vdm_barrier, header.cdm_barrier) != 0 ||
                (uint64_t)cmdOffset + (uint64_t)sizeof(header) + (uint64_t)resBytes +
                    (uint64_t)sizeof(header) > (uint64_t)CmdbufSize)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                               STATUS_INVALID_PARAMETER, where,
                               resBytes | ((ULONGLONG)CmdbufSize << 32));
                return STATUS_INVALID_PARAMETER;
            }
            RtlZeroMemory(&curRenderPlan, sizeof(curRenderPlan));
            planErr = agxw_g17_render_plan_resources(Cmdbuf + cmdOffset + sizeof(header), resBytes,
                                                     UINT64_C(19) * UINT64_C(0x200000),
                                                     &curRenderPlan);
            if (planErr != 0)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_JOB_SUBMIT_REFUSED, planErr,
                               where, resBytes);
                return planErr == AGXW_G17_RENDER_PLAN_ENOTSUPP ? STATUS_NOT_SUPPORTED
                                                                : STATUS_INVALID_PARAMETER;
            }
            haveRenderPlan = TRUE;
            renderPlanPending = TRUE;
            cmdOffset += (uint32_t)sizeof(header) + resBytes;
            continue;
        }
        if (header.cmd_type == AGXW_G17_UAPI_CMD_SET_COMPUTE_RESOURCES)
        {
            const uint32_t resBytes = header.size;
            int planErr;
            if (agxw_g17_single_command_barriers(header.vdm_barrier, header.cdm_barrier) != 0 ||
                (uint64_t)cmdOffset + (uint64_t)sizeof(header) + (uint64_t)resBytes +
                    (uint64_t)sizeof(header) > (uint64_t)CmdbufSize)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                               STATUS_INVALID_PARAMETER, where,
                               resBytes | ((ULONGLONG)CmdbufSize << 32));
                return STATUS_INVALID_PARAMETER;
            }
            RtlZeroMemory(&curComputePlan, sizeof(curComputePlan));
            planErr = agxw_g17_compute_plan_resources(Cmdbuf + cmdOffset + sizeof(header), resBytes,
                                                      UINT64_C(19) * UINT64_C(0x200000),
                                                      &curComputePlan);
            if (planErr != 0)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_COMPUTE_REFUSED, planErr,
                               where, resBytes);
                return planErr == AGXW_G17_COMPUTE_ENOTSUPP ? STATUS_NOT_SUPPORTED
                                                            : STATUS_INVALID_PARAMETER;
            }
            haveComputePlan = TRUE;
            computePlanPending = TRUE;
            cmdOffset += (uint32_t)sizeof(header) + resBytes;
            continue;
        }
        /* J715 (G16G): asahi attachment lists, kept until replaced (an empty list clears
         * one); the next render takes vertex and fragment, the next compute takes compute.
         * Not hardware commands: no barrier, no command count. */
        if (st->Boot != NULL && st->Boot->config.g16 != NULL &&
            (header.cmd_type == NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS ||
             header.cmd_type == NTASI_KMD_UAPI_SET_FRAGMENT_ATTACHMENTS ||
             header.cmd_type == NTASI_KMD_UAPI_SET_COMPUTE_ATTACHMENTS))
        {
            const uint32_t stage = (uint32_t)header.cmd_type - NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS;
            const uint32_t count = header.size / (uint32_t)sizeof(struct ntasi_kmd_uapi_attachment);
            if (header.size % sizeof(struct ntasi_kmd_uapi_attachment) != 0u ||
                count > AGXW_G17R_ATTACH_MAX ||
                (uint64_t)cmdOffset + (uint64_t)sizeof(header) + (uint64_t)header.size >
                    (uint64_t)CmdbufSize)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                               STATUS_INVALID_PARAMETER, where,
                               header.cmd_type | ((ULONGLONG)header.size << 16) |
                                   ((ULONGLONG)CmdbufSize << 32));
                return STATUS_INVALID_PARAMETER;
            }
            if (count != 0u)
                RtlCopyMemory(st->CurAttach[stage], Cmdbuf + cmdOffset + sizeof(header),
                              header.size);
            st->CurAttachCount[stage] = (uint8_t)count;
            cmdOffset += (uint32_t)sizeof(header) + header.size;
            continue;
        }
        if (header.cmd_type != NTASI_KMD_UAPI_CMD_RENDER &&
            header.cmd_type != NTASI_KMD_UAPI_CMD_COMPUTE)
        {
            AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_TYPE, STATUS_NOT_SUPPORTED,
                           where, header.cmd_type | ((ULONGLONG)header.size << 16));
            return STATUS_NOT_SUPPORTED;
        }
        {
            const BOOLEAN isCompute = (header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE);
            const BOOLEAN barrierBad =
                agxw_g17_command_barriers(header.vdm_barrier, header.cdm_barrier, vdmCount,
                                          cdmCount) != 0;
            if ((isCompute && renderPlanPending) || (!isCompute && computePlanPending))
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_TYPE,
                               STATUS_NOT_SUPPORTED, where,
                               header.cmd_type | ((ULONGLONG)header.size << 16));
                return STATUS_NOT_SUPPORTED;
            }
            if (cmdCount >= AGXW_G17R_MAX_COMMANDS || barrierBad ||
                header.size == 0u || header.size > AGXW_G17R_PAYLOAD_MAX ||
                (uint64_t)cmdOffset + (uint64_t)sizeof(header) + (uint64_t)header.size >
                    (uint64_t)CmdbufSize)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                               STATUS_INVALID_PARAMETER, where,
                               header.size | ((ULONGLONG)header.vdm_barrier << 16) |
                                   ((ULONGLONG)header.cdm_barrier << 32) |
                                   ((ULONGLONG)CmdbufSize << 48));
                /* F69, F70: a compute's framing refusal is evidence too. */
                if (isCompute)
                {
                    const uint32_t received = CmdbufSize - cmdOffset - (uint32_t)sizeof(header);
                    AgxwG17rNoteComputeRefusal(
                        st, vm, VmId, &header, Cmdbuf + cmdOffset + sizeof(header),
                        received > AGXW_G17R_PAYLOAD_MAX ? AGXW_G17R_PAYLOAD_MAX : received,
                        SubmissionFenceId, Context->ContextId, AGXW_G17_JOB_COMPUTE_STEP_FRAMING,
                        AGXW_G17_JOB_ERR_TRANSLATE,
                        barrierBad ? AGXW_G17_TRANSLATE_BARRIER_FUTURE
                                   : AGXW_G17_JOB_COMPUTE_FRAMING_SIZE);
                }
                return STATUS_INVALID_PARAMETER;
            }
            {
                AGXW_G17R_PARSED_CMD *pc = &st->ParsedCmds[cmdCount];
                RtlZeroMemory(pc, sizeof(*pc));
                pc->Header = header;
                pc->Payload = Cmdbuf + cmdOffset + sizeof(header);
                pc->Compute = isCompute;
                if (isCompute)
                {
                    pc->Attach.Compute = st->CurAttachCount[2];
                    RtlCopyMemory(pc->Attach.List, st->CurAttach[2],
                                  (SIZE_T)pc->Attach.Compute * sizeof(pc->Attach.List[0]));
                }
                else
                {
                    pc->Attach.Vertex = st->CurAttachCount[0];
                    pc->Attach.Fragment = st->CurAttachCount[1];
                    RtlCopyMemory(pc->Attach.List, st->CurAttach[0],
                                  (SIZE_T)pc->Attach.Vertex * sizeof(pc->Attach.List[0]));
                    RtlCopyMemory(pc->Attach.List + pc->Attach.Vertex, st->CurAttach[1],
                                  (SIZE_T)pc->Attach.Fragment * sizeof(pc->Attach.List[0]));
                }
                if (isCompute)
                {
                    if (haveComputePlan)
                        pc->ComputeResourcePlan = curComputePlan;
                    computePlanPending = FALSE;
                    cdmCount++;
                }
                else
                {
                    if (haveRenderPlan)
                        pc->RenderResourcePlan = curRenderPlan;
                    renderPlanPending = FALSE;
                    vdmCount++;
                }
                cmdCount++;
                cmdOffset += (uint32_t)sizeof(header) + header.size;
            }
        }
    }
    if (cmdCount == 0u || renderPlanPending || computePlanPending)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                       STATUS_INVALID_PARAMETER, where, CmdbufSize);
        return STATUS_INVALID_PARAMETER;
    }
    if (!vm->Assigned || !vm->Published)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_VM_NOT_PUBLISHED,
                       STATUS_INVALID_DEVICE_STATE, where, SubmissionFenceId);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (vm->Stale || vm->JobBroken)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT,
                       vm->Stale ? AGXW_G17_REASON_ROOT_STALE : AGXW_G17_REASON_JOB_OPEN_FAILED,
                       STATUS_INVALID_DEVICE_STATE, where, SubmissionFenceId);
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* M3: the GPU must never render through a shadow nobody synchronizes. */
    if (InterlockedCompareExchange(&st->ShadowLive, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_SHADOW_PRESENT,
                       STATUS_NOT_SUPPORTED, where,
                       (ULONGLONG)InterlockedCompareExchange(&st->ShadowLive, 0, 0));
        return STATUS_NOT_SUPPORTED;
    }
    if (st->Fences.count >= AGXW_VM_G17_FENCES ||
        (st->SharedContext != 0u
             ? (st->PendingCount + cmdCount > AGXW_G17R_PENDING_GLOBAL)
             : (vm->PendingCount + cmdCount > AGXW_G17R_PENDING)))
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_QUEUE_FULL,
                       STATUS_DEVICE_BUSY, where,
                       st->Fences.count |
                           ((ULONGLONG)(st->SharedContext != 0u ? st->PendingCount
                                                                : vm->PendingCount) << 32));
        return STATUS_DEVICE_BUSY;
    }
    /* A8: every accepted fence is newer than all earlier ones, so the ring's
     * head is always the oldest outstanding fence. A repeat (a resubmission
     * of work this path already owns or reported) or an older ID is refused
     * before anything is opened or published: running it again would report
     * one fence twice. */
    if (agxw_vm_g17_fence_admissible(&st->Fences, SubmissionFenceId) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_FENCE_REFUSED,
                       AGXW_G17_FENCE_REPEATED, where,
                       ((ULONGLONG)st->Fences.newest << 32) | SubmissionFenceId);
        return STATUS_INVALID_PARAMETER;
    }

    busyQueue = (st->SharedContext != 0u) ? (st->InflightSlot != 0u || st->PendingCount != 0u)
                                          : (vm->Inflight || vm->PendingCount != 0u);

    /* Ensure the boot's job exists before validating commands against it. */
    if (st->SharedContext != 0u)
    {
        if (!busyQueue && st->SharedJob == NULL)
        {
            const AGXW_G17R_PARSED_CMD *c0 = &st->ParsedCmds[0];
            status = AgxwG17rOpenJob(st, vm, VmId, Context, &c0->Header, c0->Payload,
                                     c0->Header.size,
                                     c0->Compute ? NULL : &c0->RenderResourcePlan,
                                     SubmissionFenceId);
            if (!NT_SUCCESS(status))
                return status;
            first = TRUE;
        }
    }
    else
    {
        if (vm->Job == NULL)
        {
            const AGXW_G17R_PARSED_CMD *c0 = &st->ParsedCmds[0];
            status = AgxwG17rOpenJob(st, vm, VmId, Context, &c0->Header, c0->Payload,
                                     c0->Header.size,
                                     c0->Compute ? NULL : &c0->RenderResourcePlan,
                                     SubmissionFenceId);
            if (!NT_SUCCESS(status))
                return status;
            first = TRUE;
        }
    }

    /* When dynamic 16 KiB UMA shadow slabs are live, ensure control streams
     * (CDM/VDM, scissor, depth-bias) are copied in from VidMm 4 KiB source
     * pages before command validation (which reads CDM stream words) and GPU
     * execution. O(1) no-op whenever no UMA shadow slabs exist. */
    if (AgxwG17RenderHasLiveShadowSlabs(Adapter))
    {
        for (uint32_t i = 0u; i < cmdCount; i++)
        {
            const AGXW_G17R_PARSED_CMD *pc = &st->ParsedCmds[i];
            if (pc->Compute && pc->Header.size >= sizeof(struct ntasi_kmd_uapi_cmd_compute))
            {
                struct ntasi_kmd_uapi_cmd_compute cc;
                RtlCopyMemory(&cc, pc->Payload, sizeof(cc));
                if (cc.cdm_ctrl_stream_base != 0u &&
                    cc.cdm_ctrl_stream_end > cc.cdm_ctrl_stream_base)
                {
                    uint64_t len = cc.cdm_ctrl_stream_end - cc.cdm_ctrl_stream_base;
                    if (len > UINT64_C(0x100000))
                        len = UINT64_C(0x100000);
                    status = AgxwSyncNonPrimaryShadowRangeForGpuLocked(
                        Adapter, VmId, cc.cdm_ctrl_stream_base, len);
                    if (!NT_SUCCESS(status))
                        return status;
                }
            }
            else if (!pc->Compute && pc->Header.size >= sizeof(struct ntasi_kmd_uapi_cmd_render))
            {
                struct ntasi_kmd_uapi_cmd_render rc;
                RtlCopyMemory(&rc, pc->Payload, sizeof(rc));
                if (rc.vdm_ctrl_stream_base != 0u)
                {
                    status = AgxwSyncNonPrimaryShadowRangeForGpuLocked(
                        Adapter, VmId, rc.vdm_ctrl_stream_base, UINT64_C(0x20000));
                    if (!NT_SUCCESS(status))
                        return status;
                }
                if (rc.isp_scissor_base != 0u)
                {
                    status = AgxwSyncNonPrimaryShadowRangeForGpuLocked(
                        Adapter, VmId, rc.isp_scissor_base, AGXW_G17R_PAGE);
                    if (!NT_SUCCESS(status))
                        return status;
                }
                if (rc.isp_dbias_base != 0u)
                {
                    status = AgxwSyncNonPrimaryShadowRangeForGpuLocked(
                        Adapter, VmId, rc.isp_dbias_base, AGXW_G17R_PAGE);
                    if (!NT_SUCCESS(status))
                        return status;
                }
            }
        }
    }

    /* Validate all commands against THIS VM synchronously before handoff,
     * primary acquisition, publication or queuing so refusals return atomically. */
    {
        struct agxw_g17_job *checkJob = (st->SharedContext != 0u) ? st->SharedJob : vm->Job;
        if (st->SharedContext != 0u)
        {
            status = AgxwG17rVmMapperLocked(st, vm, where);
            if (!NT_SUCCESS(status))
                return status;
        }
        for (uint32_t i = 0u; i < cmdCount; i++)
        {
            const AGXW_G17R_PARSED_CMD *pc = &st->ParsedCmds[i];
            if (i == 0u && first && !pc->Compute)
                continue;
            if (pc->Compute)
            {
                int result = agxw_g17_job_check_compute_vm(checkJob, vm->Mapper, pc->Payload,
                                                           pc->Header.size);
                if (result != 0)
                {
                    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_COMPUTE_REFUSED, result,
                                   where,
                                   ((ULONGLONG)checkJob->generation << 32) | SubmissionFenceId);
                    AgxwG17rNoteEvidence(st, vm, VmId, AGXW_G17_DDI_SUBMIT,
                                         AGXW_G17_REFUSAL_SITE_SUBMIT, &pc->Header, pc->Payload,
                                         pc->Header.size, SubmissionFenceId, Context->ContextId,
                                         &checkJob->refusal);
                    return result == AGXW_G17_JOB_ERR_UNSUPPORTED ? STATUS_NOT_SUPPORTED
                                                                  : STATUS_INVALID_PARAMETER;
                }
            }
            else if (checkJob != NULL && (busyQueue || cmdCount > 1u))
            {
                int result = agxw_g17_job_check_render_vm(checkJob, vm->Mapper, pc->Payload,
                                                          pc->Header.size);
                if (result != 0)
                {
                    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_JOB_SUBMIT_REFUSED,
                                   result, where,
                                   ((ULONGLONG)checkJob->generation << 32) | SubmissionFenceId);
                    AgxwG17rNoteEvidence(st, vm, VmId, AGXW_G17_DDI_SUBMIT,
                                         AGXW_G17_REFUSAL_SITE_SUBMIT, &pc->Header, pc->Payload,
                                         pc->Header.size, SubmissionFenceId, Context->ContextId,
                                         &checkJob->refusal);
                    return STATUS_INVALID_PARAMETER;
                }
            }
        }
    }

    if (st->SharedContext != 0u && !busyQueue && !first &&
        (st->SharedJobOwner != VmId || st->ActiveSlot != VmId))
    {
        status = AgxwG17rHandOffToVmLocked(st, vm, VmId, AGXW_G17_DDI_JOB_SUBMIT,
                                           Context->ContextId, &lost);
        if (lost)
        {
            AgxwG17rLose(st, st->SharedJob, (LONG)status);
            AgxwG17rDropOutstanding(st);
            return status;
        }
        if (!NT_SUCCESS(status))
            return status;
    }

    status = AgxwPrimaryWritesAcquireLocked(Adapter, VmId, Private, PrivateBytes, &primaryWrites);
    if (!NT_SUCCESS(status))
        return status;

    /* Publish as many leading commands as fit directly onto the live depth-8
     * hardware pipeline (zero VidSch roundtrips between commands!), queuing any
     * overflow / geometry-miss / engine-switch tail onto PendingQueue in order. */
    for (uint32_t i = 0u; i < cmdCount; i++)
    {
        const AGXW_G17R_PARSED_CMD *pc = &st->ParsedCmds[i];
        const BOOLEAN isFinal = (i + 1u == cmdCount);
        AGXW_PRIMARY_WRITE_SET *cmdPrimary = isFinal ? primaryWrites : NULL;
        BOOLEAN canDirectPublish = FALSE;

        if (!queuedAny)
        {
            if (st->SharedContext != 0u)
            {
                if (st->InflightSlot == 0u && st->PendingCount == 0u)
                {
                    canDirectPublish = TRUE;
                }
                else if (st->InflightSlot == VmId &&
                         st->PendingCount == 0u &&
                         st->SharedJobOwner == VmId &&
                         st->ActiveSlot == VmId &&
                         vm->Job != NULL &&
                         !vm->JobBroken && !vm->Stale && !vm->Redirected &&
                         vm->InflightCount > 0u &&
                         vm->InflightCount < AGXW_G17_JOB_MAX_INFLIGHT &&
                         !AgxwPrimaryWritesHasStandardPrimary(cmdPrimary) &&
                         !AgxwG17rVmHasStandardPrimaryInflight(vm) &&
                         (pc->Compute
                              ? (agxw_g17_job_can_pipeline_compute(vm->Job) != 0)
                              : (agxw_g17_job_can_pipeline(vm->Job, pc->Payload,
                                                           pc->Header.size) != 0)))
                {
                    canDirectPublish = TRUE;
                }
            }
            else
            {
                if (!vm->Inflight && vm->PendingCount == 0u)
                {
                    canDirectPublish = TRUE;
                }
                else if (vm->InflightCount > 0u &&
                         vm->PendingCount == 0u &&
                         vm->Job != NULL &&
                         !vm->JobBroken && !vm->Stale && !vm->Redirected &&
                         vm->InflightCount < AGXW_G17_JOB_MAX_INFLIGHT &&
                         !AgxwPrimaryWritesHasStandardPrimary(cmdPrimary) &&
                         !AgxwG17rVmHasStandardPrimaryInflight(vm) &&
                         (pc->Compute
                              ? (agxw_g17_job_can_pipeline_compute(vm->Job) != 0)
                              : (agxw_g17_job_can_pipeline(vm->Job, pc->Payload,
                                                           pc->Header.size) != 0)))
                {
                    canDirectPublish = TRUE;
                }
            }
        }

        if (canDirectPublish)
        {
            const BOOLEAN wasPipelined = (vm->InflightCount > 0u);
            const BOOLEAN replayFirst = (i == 0u && first && !pc->Compute);
            const BOOLEAN prepMultiStandard =
                (i == 0u && !isFinal && AgxwPrimaryWritesHasStandardPrimary(primaryWrites));
            if (prepMultiStandard)
            {
                /* Validate Standard Primary readiness and copy CPU->Native ONCE
                 * before command 0 runs; mark Published ONLY after command 0
                 * succeeds so a failure never leaves StandardGpuActive stuck or
                 * quarantines the backbuffer. */
                status = AgxwPrimaryWritesValidateLocked(Adapter, primaryWrites, TRUE);
                if (!NT_SUCCESS(status))
                {
                    AgxwPrimaryWritesCancelLocked(Adapter, &primaryWrites);
                    return status;
                }
            }
            status = AgxwG17rPublish(
                st, vm, VmId, &pc->Header, &pc->Attach,
                replayFirst ? NULL : pc->Payload,
                replayFirst ? 0u : pc->Header.size,
                pc->Compute ? &pc->ComputeResourcePlan : NULL,
                pc->Compute ? NULL : &pc->RenderResourcePlan,
                SubmissionFenceId, Context->ContextId, cmdPrimary,
                !AgxwPrimaryWritesHasStandardPrimary(cmdPrimary), isFinal, &lost);
            if (!NT_SUCCESS(status))
            {
                if (lost || publishedAny)
                {
                    if (primaryWrites != NULL)
                        AgxwPrimaryWritesQuarantineLocked(Adapter, &primaryWrites);
                    if (publishedAny)
                    {
                        (VOID)agxw_vm_g17_fence_push(&st->Fences, SubmissionFenceId, VmId,
                                                     AGXW_VM_G17_FENCE_FAULTED);
                    }
                    AgxwG17rLose(st, vm->Job, (LONG)status);
                    AgxwG17rDropOutstanding(st);
                }
                else
                {
                    AgxwPrimaryWritesCancelLocked(Adapter, &primaryWrites);
                }
                return status;
            }
            if (prepMultiStandard)
                AgxwPrimaryWritesPublishedLocked(primaryWrites);
            if (wasPipelined)
                (VOID)InterlockedIncrement(&st->PipelineHits);
            if (isFinal)
                primaryWrites = NULL;
            publishedAny = TRUE;
            finalPublished = isFinal;
        }
        else
        {
            AGXW_G17R_PENDING_SUBMIT *p =
                (st->SharedContext != 0u)
                    ? &st->PendingQueue[(st->PendingHead + st->PendingCount) %
                                        AGXW_G17R_PENDING_GLOBAL]
                    : &vm->Pending[(vm->PendingHead + vm->PendingCount) % AGXW_G17R_PENDING];
            p->Slot = VmId;
            p->Fence = SubmissionFenceId;
            p->Bytes = pc->Header.size;
            p->Header = pc->Header;
            p->ContextId = Context->ContextId;
            p->ComputeResourcePlan = pc->ComputeResourcePlan;
            p->RenderResourcePlan = pc->RenderResourcePlan;
            p->Attach = pc->Attach;
            p->PrimaryWrites = cmdPrimary;
            p->PrepPrimaryWrites =
                (i == 0u && !isFinal && AgxwPrimaryWritesHasStandardPrimary(primaryWrites))
                    ? primaryWrites
                    : NULL;
            p->FinalInSubmit = isFinal;
            RtlCopyMemory(p->Payload, pc->Payload, pc->Header.size);
            if (st->SharedContext != 0u)
            {
                st->PendingCount++;
                vm->PendingCount++;
                (VOID)InterlockedIncrement(&st->PendingQueueHits);
                {
                    LONG curPeak = InterlockedCompareExchange(&st->PendingQueuePeak, 0, 0);
                    if ((LONG)st->PendingCount > curPeak)
                        (VOID)InterlockedExchange(&st->PendingQueuePeak, (LONG)st->PendingCount);
                }
            }
            else
            {
                vm->PendingCount++;
            }
            if (isFinal)
                primaryWrites = NULL;
            queuedAny = TRUE;
        }
    }

    (VOID)agxw_vm_g17_fence_push(&st->Fences, SubmissionFenceId, VmId,
                                 finalPublished ? AGXW_VM_G17_FENCE_PUBLISHED
                                                : AGXW_VM_G17_FENCE_QUEUED);
    AgxwG17rSyncOutstanding(st);
    AgxwG17rNoteWalkedLocked(st, vm); /* boot 2, M3 (a) */
    *ArmPoll = TRUE;
    if (WakeTaWatch != NULL && publishedAny && AgxwG17RenderHasTaWatch(Adapter))
        *WakeTaWatch = TRUE;
    return STATUS_SUCCESS;
}

/* ---- VidMm page-table changes (BuildPagingBuffer, DeviceLock held) ------------------- */

/* Fix 1c: VidMm rewrote a non-leaf table of `Process`. Any PDE above a table
 * holding driver leaves may now name a different (or no) child: re-assert
 * every driver mapping of every job in that process before anything else
 * runs. The address space is idle (PageTableUpdateRequireAddressSpaceIdle). */
_Use_decl_annotations_
VOID AgxwG17RenderPageTableChangedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, UINT Level)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || Process == NULL || Level == 0u ||
        InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
        return;
    for (ULONG v = 1; v < AGXW_VM_CONTEXT_COUNT; v++)
    {
        AGXW_G17R_VM *vm = &st->Vm[v];

        /* Fast path: if every root/mid PDE covering this VM's driver VA
         * subtree is bit-for-bit identical to the verified snapshot, a client
         * non-leaf PDE update could not have altered any driver leaf table. */
        if (vm->Assigned && vm->Process == Process &&
            AgxwG17rDriverPdesIntactLocked(st, vm))
        {
            (VOID)InterlockedIncrement(&st->ObjectsCheckSkipped);
            continue;
        }
        /* Any non-leaf PDE change touching the driver subtree invalidates
         * cached UAT object verification for ALL VMs of Process, forcing
         * re-verification before their next submit. */
        if (vm->Assigned && vm->Process == Process)
        {
            vm->ObjectsVerified = FALSE;
            vm->VerifiedObjectCount = 0u;
            vm->DriverPdeSnapValid = FALSE;
        }
        /* A11: a job not yet rebound to this VM has no objects under it. */
        if (!vm->Assigned || vm->Process != Process || vm->Job == NULL || vm->JobBroken ||
            vm->Stale || vm->Redirected || vm->HandOff)
            continue;
        (VOID)InterlockedIncrement(&st->ObjectsCheckFull);
        if (AgxwG17rObjectsIntactLocked(st, vm, v, AGXW_G17_DDI_BUILD_PAGING,
                                        AGXW_G17_VM_CHECK_REASSERT_ON_MISMATCH))
        {
            vm->ObjectsVerified = TRUE;
            vm->VerifiedObjectCount = vm->ObjectCount;
            AgxwG17rCaptureDriverPdesLocked(st, vm);
            continue;
        }
        if (vm->Inflight || vm->PendingCount != 0u)
        {
            /* Work the firmware may still run through a hole: terminal. The
             * running generation is reported as a fault, never left to time out. */
            struct agxw_vm_g17_fence *f =
                vm->Inflight ? agxw_vm_g17_fence_find(&st->Fences, vm->InflightFence, v) : NULL;

            if (f != NULL)
                f->state = AGXW_VM_G17_FENCE_FAULTED;
            AgxwG17rLose(st, vm->Job, AGXW_G17_JOB_ERR_MAPPING); /* boot 2: the GPU off first */
            AgxwG17rDropOutstanding(st);
            return;
        }
    }
}

static UCHAR AgxwG17LeafEditState(const uint64_t *Entries, ULONG Index, ULONG SkipFirst, ULONG SkipCount)
{
    if (Index - SkipFirst < SkipCount)
        return 2u;
    return Entries != NULL && (Entries[Index] & NTASI_AGX_UAT_PTE_VALID) != 0u;
}

VOID AgxwG17TraceLeafEdit(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin,
                          uint64_t FirstVa, ULONG Count, UCHAR Operation, UCHAR Flags,
                          const uint64_t *Entries, ULONG SkipFirst, ULONG SkipCount)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    if (st == NULL || Twin == NULL || Twin->OwnerProcess == NULL || !Count)
        return;
    ULONG64 owner = AgxwProcessOrdinalLocked(Adapter, Twin->OwnerProcess);
    if (!owner)
        return;
    ULONG slot = (ULONG)(Twin - Adapter->PageTableShadows) + 1u;
    if (st->LeafEditCount && (Operation == 'T' || Operation == 'A')) {
        AGXW_LEAF_EDIT *prev = &st->LeafEdits[(st->LeafEditCount - 1u) % RTL_NUMBER_OF(st->LeafEdits)];
        if (prev->OwnerOrdinal == owner && prev->TwinSlot == slot && prev->Operation == Operation &&
            prev->Flags == Flags && prev->FirstVa + (uint64_t)prev->Count * NTASI_AGX_UAT_PAGE_SIZE == FirstVa) {
            prev->Count += Count;
            return;
        }
    }
    ULONG start = 0u;
    while (start < Count) {
        UCHAR state = AgxwG17LeafEditState(Entries, start, SkipFirst, SkipCount);
        ULONG end = start + 1u;
        while (end < Count && AgxwG17LeafEditState(Entries, end, SkipFirst, SkipCount) == state)
            end++;
        AGXW_LEAF_EDIT *edit = &st->LeafEdits[st->LeafEditCount++ % RTL_NUMBER_OF(st->LeafEdits)];
        edit->OwnerOrdinal = owner;
        edit->FirstVa = FirstVa + (uint64_t)start * NTASI_AGX_UAT_PAGE_SIZE;
        edit->Count = end - start;
        edit->TwinSlot = slot;
        edit->Operation = Operation;
        edit->Flags = Flags;
        edit->State = state;
        start = end;
    }
}

VOID AgxwG17TraceLeafHistory(PAGXW_ADAPTER Adapter, ULONG VmId, uint64_t Va, BOOLEAN Control)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    if (st == NULL || VmId >= AGXW_VM_CONTEXT_COUNT || !Va)
        return;
    ULONG64 owner = AgxwProcessOrdinalLocked(Adapter, st->Vm[VmId].Process);
    ULONG64 at = st->LeafEditCount;
    ULONG inspected = 0u, matches = 0u;
    ULONG tag = (Control ? 0x58u : 0x57u) << 24;
    while (at && inspected < RTL_NUMBER_OF(st->LeafEdits) && matches < 5u) {
        inspected++;
        const AGXW_LEAF_EDIT *e = &st->LeafEdits[--at % RTL_NUMBER_OF(st->LeafEdits)];
        if (e->OwnerOrdinal != owner || Va < e->FirstVa ||
            (Va - e->FirstVa) / NTASI_AGX_UAT_PAGE_SIZE >= e->Count)
            continue;
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                       (LONG)((e->TwinSlot << 16) | e->Count),
                       tag | ((ULONG)e->Operation << 16) | ((ULONG)e->Flags << 8) | e->State,
                       e->FirstVa);
        matches++;
    }
    if (!matches)
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                       (LONG)inspected, tag, Va);
}

/* Fix 1b: the paging path skipped VidMm leaf writes that landed in the driver
 * range. Valid ones would mean VidMm placed a client page there. */
_Use_decl_annotations_
VOID AgxwG17RenderNoteLeafSkip(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Skipped,
                               ULONG ValidSkipped, ULONGLONG FirstVa)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG detail;

    AGXW_UNUSED(Process);
    if (st == NULL || Skipped == 0u)
        return;
    if (ValidSkipped != 0u && Process != NULL)
    {
        for (ULONG v = 1u; v < AGXW_VM_CONTEXT_COUNT; v++)
        {
            if (st->Vm[v].Assigned && st->Vm[v].Process == Process)
            {
                st->Vm[v].ObjectsVerified = FALSE;
                st->Vm[v].VerifiedObjectCount = 0u;
            }
        }
    }
    if (ValidSkipped == 0u &&
        InterlockedIncrement(&st->LeafSkipsJournaled) > AGXW_G17R_SKIP_JOURNAL)
        return;
    detail = (FirstVa & UINT64_C(0x3ffffffffff)) |
             ((ULONGLONG)(Skipped > 0x7ffu ? 0x7ffu : Skipped) << 42) |
             ((ULONGLONG)(ValidSkipped > 0x7ffu ? 0x7ffu : ValidSkipped) << 53);
    AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_DRIVER_RANGE_SKIP,
                   ValidSkipped != 0u ? STATUS_CONFLICTING_ADDRESSES : STATUS_SUCCESS, 0, detail);
}

_Use_decl_annotations_
VOID AgxwG17RenderNotePartialLeaf(PAGXW_ADAPTER Adapter, ULONG StartIndex, ULONG Count,
                                  ULONG Valid, ULONGLONG FirstVa)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG detail;

    if (st == NULL || Count == 0u)
        return;
    detail = (FirstVa & UINT64_C(0x3ffffffffff)) |
             ((ULONGLONG)(Count > 0x7ffu ? 0x7ffu : Count) << 42) |
             ((ULONGLONG)(Valid > 0x7ffu ? 0x7ffu : Valid) << 53);
    AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PARTIAL_LEAF,
                   STATUS_SUCCESS, StartIndex, detail);
}

/* ---- Never-fail paging (0.19.17.0, FAILURE-MODES-singlepage.md B) -------------------- */

/* Dropped updates journaled per boot before only powers of two of the adapter
 * count are (FAILURE-MODES D8). */
#define AGXW_G17R_DROP_JOURNAL 16

/* BuildPagingBuffer dropped a level-0 update of `Process`: journal it and, if
 * any of the process's VMs still has a generation running or queued (VidMm
 * should have idled the address space first), treat it like fix 1c's lost
 * mapping: fault the running fence, drop the outstanding work, adapter lost
 * (FAILURE-MODES D6). A VM with dropped binds never reaches the GPU. */
_Use_decl_annotations_
VOID AgxwG17RenderNoteDroppedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Where,
                                    LONG Status, ULONGLONG Detail, LONG AdapterCount)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || Process == NULL)
        return;
    /* Every process's first drop (the one its submit refusals name), the
     * first AGXW_G17R_DROP_JOURNAL of the boot, then powers of two. */
    if (((Where >> 22) & 0x3ffu) == 1u || AdapterCount <= AGXW_G17R_DROP_JOURNAL ||
        (AdapterCount & (AdapterCount - 1)) == 0)
        AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, Status,
                       Where, Detail);
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
        return;
    for (ULONG v = 1; v < AGXW_VM_CONTEXT_COUNT; v++)
    {
        AGXW_G17R_VM *vm = &st->Vm[v];
        struct agxw_vm_g17_fence *f;

        if (!vm->Assigned || vm->Process != Process || vm->Job == NULL ||
            (!vm->Inflight && vm->PendingCount == 0u))
            continue;
        f = vm->Inflight ? agxw_vm_g17_fence_find(&st->Fences, vm->InflightFence, v) : NULL;
        if (f != NULL)
            f->state = AGXW_VM_G17_FENCE_FAULTED;
        AgxwG17rLose(st, vm->Job, AGXW_G17_JOB_ERR_MAPPING); /* boot 2: the GPU off first */
        AgxwG17rDropOutstanding(st);
        return;
    }
}

/* SubmitCommandVirtual, DeviceLock held, after the context resolved: refuse
 * every G17 submit of a process whose binds were dropped (FAILURE-MODES D4).
 * The line names the drop: status = the process's count, detail = its first
 * drop (agxw_g17_ddi_binds_dropped_detail). */
_Use_decl_annotations_
NTSTATUS AgxwG17RenderBindsDroppedLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context,
                                         uint32_t VmId, UINT SubmissionFenceId)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    HANDLE process = NULL;
    uint64_t va = 0u;
    ULONG detail = 0u, operation = 0u, level = 0u, flags = 0u;
    LONG count = 0;
    BOOLEAN dropped;

    AGXW_UNUSED(SubmissionFenceId);
    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_SUCCESS;
    if (Context != NULL && Context->Device != NULL)
        process = Context->Device->KmdProcess;
    dropped = AgxwProcessDroppedUpdatesLocked(Adapter, process, &count, &va, &detail,
                                              &operation, &level, &flags);
    if (!dropped && st->Vm[VmId].Assigned && st->Vm[VmId].Process != process)
        dropped = AgxwProcessDroppedUpdatesLocked(Adapter, st->Vm[VmId].Process, &count, &va,
                                                  &detail, &operation, &level, &flags);
    if (!dropped)
        return STATUS_SUCCESS;
    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_BINDS_DROPPED, count,
                   AGXW_G17R_WHERE(VmId, st->Vm[VmId].Context,
                                   Context != NULL ? Context->ContextId : 0u),
                   agxw_g17_ddi_binds_dropped_detail(va, detail, operation, flags, level));
    return STATUS_INVALID_DEVICE_STATE;
}

_Use_decl_annotations_
VOID AgxwG17RenderShadowCounters(PAGXW_ADAPTER Adapter, LONG *Leases, LONG *Live)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    *Leases = st != NULL ? InterlockedCompareExchange(&st->ShadowLeases, 0, 0) : 0;
    *Live = st != NULL ? InterlockedCompareExchange(&st->ShadowLive, 0, 0) : 0;
}

/* ---- Completion (the 2 ms poll worker) ---------------------------------------------- */

/* DeviceLock held: CPU access requires real retirement, including retained
 * owner slots, not only a zero software fence counter. */
BOOLEAN AgxwG17RenderCpuAccessReadyLocked(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    if (st == NULL || st->Boot == NULL || !st->Boot->running || st->Boot->faulted ||
        InterlockedCompareExchange(&st->Lost, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->TimeoutPending, 0, 0) != 0 ||
        Adapter->G17PrimaryWriteQuarantineCount != 0)
        return FALSE;
    if (st->SharedJob != NULL && !agxw_g17_job_retirement_proven(st->SharedJob))
        return FALSE;
    for (ULONG i = 0; i < AGXW_G17R_SLOTS; i++) {
        AGXW_G17R_VM *vm = &st->Vm[i];
        if (vm->Inflight || vm->PendingCount != 0 || AgxwG17rVmHasPrimaryWrites(vm) ||
            vm->JobBroken || (vm->Job != NULL && !agxw_g17_job_retirement_proven(vm->Job)))
            return FALSE;
    }
    return TRUE;
}

_Use_decl_annotations_
LONG AgxwG17RenderOutstandingCount(PAGXW_ADAPTER Adapter)
{
    /* Producer S1: copies_with_gpu_outstanding (AgxwSnapshotCopyV2). */
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL ? InterlockedCompareExchange(&st->Outstanding, 0, 0) : 0;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderWorkOutstanding(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL && (InterlockedCompareExchange(&st->Outstanding, 0, 0) > 0 ||
                          InterlockedCompareExchange(&st->TimeoutPending, 0, 0) != 0 ||
                          (st->IdleServiceMs != 0u &&
                           InterlockedCompareExchange(&st->Lost, 0, 0) == 0 &&
                           st->Boot->running && !st->Boot->faulted));
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderFencesOutstanding(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL && InterlockedCompareExchange(&st->Outstanding, 0, 0) > 0;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderIdlePollDue(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG now;
    ULONGLONG lastWork;
    ULONGLONG lastPoll;

    if (st == NULL)
        return FALSE;
    if (InterlockedCompareExchange(&st->TimeoutPending, 0, 0) != 0)
        return TRUE;
    if (InterlockedCompareExchange(&st->JournalUrgent, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->PersistPending, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->RefusalRecordPending, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->RefusalCountPending, 0, 0) != 0)
        return TRUE;
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0 ||
        st->Boot == NULL || !st->Boot->running || st->Boot->faulted)
        return FALSE;
    now = KeQueryInterruptTime();
    lastWork = (ULONGLONG)InterlockedCompareExchange64(&st->LastWorkTime, 0, 0);
    lastPoll = (ULONGLONG)InterlockedCompareExchange64(&st->LastIdlePoll, 0, 0);
    if (st->Boot->current_effort != 0u)
    {
        ULONG holdMs = st->IdleEffortHoldMs;
        if (InterlockedCompareExchange(&st->ThermalLevel, 0, 0) >= 1 && holdMs > 32u)
            holdMs = 32u;
        if (now >= lastWork && now - lastWork >= (ULONGLONG)holdMs * 10000ULL)
            return TRUE;
    }
    if (st->IdleServiceMs != 0u)
    {
        ULONGLONG refTime = lastPoll > lastWork ? lastPoll : lastWork;
        if (now >= refTime && now - refTime >= (ULONGLONG)st->IdleServiceMs * 10000ULL)
            return TRUE;
    }
    return FALSE;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderNeedsFastPoll(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL &&
           (InterlockedCompareExchange(&st->FastPollNeeded, 0, 0) != 0 ||
            InterlockedCompareExchange(&st->HeadNotifyPending, 0, 0) != 0);
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderNeedsTimerFastPoll(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL &&
           (InterlockedCompareExchange(&st->FastPollNeeded, 0, 0) >= 2 ||
            InterlockedCompareExchange(&st->HeadNotifyPending, 0, 0) != 0);
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderHasTaWatch(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL && st->TaThreadPollMaxUs != 0u &&
           InterlockedCompareExchange(&st->TaWatchActive, 0, 0) != 0;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderPeekTaReady(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    struct agxw_g17_job *job;
    uint32_t outerHead;

    if (st == NULL || InterlockedCompareExchange(&st->TaWatchActive, 0, 0) == 0)
        return FALSE;
    KeMemoryBarrier();
    job = st->TaWatchJob;
    outerHead = (uint32_t)InterlockedCompareExchange(&st->TaWatchOuterHead, 0, 0);
    if (job == NULL)
        return FALSE;
    return agxw_g17_job_ta_split_ready_at(job, outerHead) != 0;
}

_Use_decl_annotations_
ULONG AgxwG17RenderTaPollMaxUs(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL ? st->TaThreadPollMaxUs : 0u;
}

_Use_decl_annotations_
VOID AgxwG17RenderNoteTaPollOutcome(PAGXW_ADAPTER Adapter, BOOLEAN Hit)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL)
        return;
    if (Hit)
        (VOID)InterlockedIncrement(&st->TaPollHits);
    else
        (VOID)InterlockedIncrement(&st->TaPollMisses);
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderHoldsFence(PAGXW_ADAPTER Adapter, UINT Fence)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    uint64_t snapshot;

    if (st == NULL)
        return FALSE;
    snapshot = (uint64_t)InterlockedCompareExchange64(&st->FenceSnapshot, 0, 0);
    if (!agxw_vm_g17_fence_holds(snapshot, (uint32_t)Fence))
        return FALSE;
    if (InterlockedExchange(&st->LastHeldFence, (LONG)Fence) != (LONG)Fence)
        AgxwG17rRecord(st, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_FENCE_REFUSED,
                       AGXW_G17_FENCE_HELD, 0,
                       ((ULONGLONG)(uint32_t)snapshot << 32) | (uint32_t)Fence);
    return TRUE;
}

/* DeviceLock held. Wave 5 (Option 2A): while Slot has room in its depth-8
 * hardware pipeline, pull contiguous same-VM, same-geometry paired renders
 * from the head of St->PendingQueue straight onto the live hardware ring. */
static int AgxwG17rRefillPipelineLocked(AGXW_G17R_STATE *St, ULONG Slot)
{
    AGXW_G17R_VM *vm;

    if (St->SharedContext == 0u || Slot == 0u || Slot >= AGXW_VM_CONTEXT_COUNT)
        return 0;
    vm = &St->Vm[Slot];
    if (!vm->Assigned || !vm->Published || vm->Job == NULL ||
        vm->JobBroken || vm->Stale || vm->Redirected ||
        St->InflightSlot != Slot || St->SharedJobOwner != Slot ||
        St->ActiveSlot != Slot || AgxwG17rVmHasStandardPrimaryInflight(vm))
        return 0;
    while (St->PendingCount != 0u && vm->InflightCount > 0u &&
           vm->InflightCount < AGXW_G17_JOB_MAX_INFLIGHT)
    {
        AGXW_G17R_PENDING_SUBMIT *p = &St->PendingQueue[St->PendingHead];
        AGXW_PRIMARY_WRITE_SET *primaryWrites;
        struct agxw_vm_g17_fence *f;
        BOOLEAN lost = FALSE;
        NTSTATUS status;

        const BOOLEAN pCompute = p->Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE;
        const BOOLEAN pFinal = p->FinalInSubmit;
        if (p->Slot != Slot ||
            (p->Header.cmd_type != NTASI_KMD_UAPI_CMD_RENDER && !pCompute) ||
            AgxwPrimaryWritesHasStandardPrimary(p->PrimaryWrites) ||
            p->PrepPrimaryWrites != NULL ||
            (pCompute ? (agxw_g17_job_can_pipeline_compute(vm->Job) == 0)
                      : (agxw_g17_job_can_pipeline(vm->Job, p->Payload, p->Bytes) == 0)))
            break;
        primaryWrites = p->PrimaryWrites;
        p->PrimaryWrites = NULL;
        St->PendingHead = (St->PendingHead + 1u) % AGXW_G17R_PENDING_GLOBAL;
        St->PendingCount--;
        if (vm->PendingCount != 0u)
            vm->PendingCount--;
        f = agxw_vm_g17_fence_find(&St->Fences, p->Fence, Slot);
        status = AgxwG17rPublish(St, vm, Slot, &p->Header, &p->Attach, p->Payload, p->Bytes,
                                 pCompute ? &p->ComputeResourcePlan : NULL,
                                 pCompute ? NULL : &p->RenderResourcePlan,
                                 p->Fence, p->ContextId, primaryWrites, FALSE, pFinal, &lost);
        if (NT_SUCCESS(status))
        {
            if (f != NULL && pFinal)
                f->state = AGXW_VM_G17_FENCE_PUBLISHED;
            (VOID)InterlockedIncrement(&St->PipelineHits);
            St->LastServiceDrainedPending = TRUE;
            continue;
        }
        vm->JobBroken = TRUE;
        if (lost)
            AgxwPrimaryWritesQuarantineLocked(St->Adapter, &primaryWrites);
        else
            AgxwPrimaryWritesCancelLocked(St->Adapter, &primaryWrites);
        if (f != NULL)
            f->state = AGXW_VM_G17_FENCE_FAULTED;
        AgxwG17rLose(St, St->SharedJob, (LONG)status);
        AgxwG17rDropOutstanding(St);
        return lost ? AGXW_G17_JOB_ERR_FIRMWARE : AGXW_G17_JOB_ERR_STATE;
    }
    return 0;
}

/* DeviceLock held. Drain global FIFO pending submits (Item 50) while nothing
 * is in flight, handing off the shared job & TTBAT slot between VMs in strict
 * submission order, then filling up to depth-8 same-VM pipelined slots.
 * Returns 0, or a negative job result after terminal loss. */
static int AgxwG17rDrainPendingLocked(AGXW_G17R_STATE *St)
{
    while (St->PendingCount != 0u && St->InflightSlot == 0u)
    {
        AGXW_G17R_PENDING_SUBMIT *p = &St->PendingQueue[St->PendingHead];
        ULONG nextSlot = p->Slot;
        AGXW_G17R_VM *nextVm =
            (nextSlot != 0u && nextSlot < AGXW_VM_CONTEXT_COUNT) ? &St->Vm[nextSlot] : NULL;
        AGXW_PRIMARY_WRITE_SET *primaryWrites = p->PrimaryWrites;
        AGXW_PRIMARY_WRITE_SET *prepPrimary = p->PrepPrimaryWrites;
        const BOOLEAN pFinal = p->FinalInSubmit;
        struct agxw_vm_g17_fence *f;
        BOOLEAN lost = FALSE;
        NTSTATUS status;

        p->PrimaryWrites = NULL;
        p->PrepPrimaryWrites = NULL;
        St->PendingHead = (St->PendingHead + 1u) % AGXW_G17R_PENDING_GLOBAL;
        St->PendingCount--;
        if (nextVm != NULL && nextVm->PendingCount != 0u)
            nextVm->PendingCount--;
        f = agxw_vm_g17_fence_find(&St->Fences, p->Fence, nextSlot);
        if (nextVm == NULL || !nextVm->Assigned || !nextVm->Published)
        {
            status = STATUS_INVALID_DEVICE_STATE;
        }
        else
        {
            status = STATUS_SUCCESS;
            if (St->SharedJobOwner != nextSlot || St->ActiveSlot != nextSlot)
                status = AgxwG17rHandOffToVmLocked(St, nextVm, nextSlot, AGXW_G17_DDI_SERVICE,
                                                   p->ContextId, &lost);
            if (NT_SUCCESS(status) && prepPrimary != NULL)
                status = AgxwPrimaryWritesValidateLocked(St->Adapter, prepPrimary, TRUE);
            if (NT_SUCCESS(status))
                status = AgxwG17rPublish(
                    St, nextVm, nextSlot, &p->Header, &p->Attach, p->Payload, p->Bytes,
                    p->Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE ? &p->ComputeResourcePlan
                                                                     : NULL,
                    p->Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE ? NULL
                                                                     : &p->RenderResourcePlan,
                    p->Fence, p->ContextId, primaryWrites, FALSE, pFinal, &lost);
        }
        if (NT_SUCCESS(status))
        {
            int refill;
            if (prepPrimary != NULL)
                AgxwPrimaryWritesPublishedLocked(prepPrimary);
            if (f != NULL && pFinal)
                f->state = AGXW_VM_G17_FENCE_PUBLISHED;
            St->LastServiceDrainedPending = TRUE;
            refill = AgxwG17rRefillPipelineLocked(St, nextSlot);
            if (refill < 0)
                return refill;
            continue;
        }
        /* An accepted packet the job could not run: report it as a fault (TDR)
         * rather than as work that ran. Terminal either way (H8: GPU off). */
        if (nextVm != NULL)
            nextVm->JobBroken = TRUE;
        if (lost)
            AgxwPrimaryWritesQuarantineLocked(St->Adapter, &primaryWrites);
        else
            AgxwPrimaryWritesCancelLocked(St->Adapter, &primaryWrites);
        if (f != NULL)
            f->state = AGXW_VM_G17_FENCE_FAULTED;
        AgxwG17rLose(St, St->SharedJob, (LONG)status);
        AgxwG17rDropOutstanding(St);
        return lost ? AGXW_G17_JOB_ERR_FIRMWARE : AGXW_G17_JOB_ERR_STATE;
    }
    return 0;
}

/* DeviceLock held. One bounded service step for one slot (live or retained).
 * Retires all completed oldest pipelined slots, refills open pipeline slots
 * from same-VM pending submits, or drains pending work when idle.
 * Returns 0, or a negative job result after which the adapter is lost. */
static int AgxwG17rServiceSlotLocked(AGXW_G17R_STATE *St, ULONG Slot, BOOLEAN DeferCrossVmDrain)
{
    AGXW_G17R_VM *vm = &St->Vm[Slot];
    BOOLEAN retiredAny = FALSE;

    if (!vm->Inflight || vm->Job == NULL)
        return 0;
    while (vm->InflightCount > 0u && vm->Job != NULL)
    {
        AGXW_G17R_INFLIGHT_SLOT *headSlot = &vm->InflightSlots[vm->InflightHead];
        const UINT headFence = headSlot->Fence;
        const uint32_t headGen = headSlot->Generation;
        const BOOLEAN wasTa = (vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_TA);
        const BOOLEAN wasDraw = (vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_DRAW);
        const BOOLEAN wasCompute = (vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE);
        struct agxw_vm_g17_fence *f;
        uint64_t tag = 0;
        int result;

        result = agxw_g17_job_service(vm->Job, &tag);
        if (wasTa && result >= 0 && vm->Job->inflight_phase != AGXW_G17_JOB_PHASE_TA)
        {
            const struct agxw_g17_job_generation *genRec =
                agxw_g17_job_generation_record(vm->Job, headGen);
            uint64_t hwTaDelta = AgxwG17rReadHwTimestampDelta(
                vm->Job, headGen, FALSE, genRec != NULL ? genRec->split_ta_end : 0u);
            if (hwTaDelta != 0u)
            {
                (VOID)InterlockedIncrement64(&St->HwTaCount);
                (VOID)InterlockedExchangeAdd64(&St->HwTaTotalTicks, (LONG64)hwTaDelta);
            }
            headSlot->SplitTaRecorded = TRUE;
            if (headSlot->SubmitQpc != 0 && headSlot->FragQpc == 0)
            {
                LARGE_INTEGER taFreq = {0};
                LARGE_INTEGER taQpc = KeQueryPerformanceCounter(&taFreq);
                if (taFreq.QuadPart > 0 && taQpc.QuadPart > headSlot->SubmitQpc)
                {
                    LONG64 taUs = ((taQpc.QuadPart - headSlot->SubmitQpc) * 1000000ll) /
                                  taFreq.QuadPart;
                    (VOID)InterlockedIncrement64(&St->TaCount);
                    (VOID)InterlockedExchangeAdd64(&St->TaTotalUs, taUs);
                }
                headSlot->FragQpc = taQpc.QuadPart;
                AgxwG17rVmSyncHead(vm);
            }
        }
        /* Watchdog-race killer: when AIC 1126 delivers the GFX completion IRQ
         * slightly before all GPU completion memory fields finish settling across
         * the SoC fabric, spin briefly (<= 50 us) to retire immediately rather
         * than waiting for the fallback timer. */
        if ((wasDraw || wasCompute) && result == AGXW_G17_JOB_SERVICE_PENDING &&
            agxw_g17_job_needs_settle(vm->Job) != 0)
        {
            for (ULONG settle = 0u; settle < 10u; settle++)
            {
                KeStallExecutionProcessor(5u);
                result = agxw_g17_job_service(vm->Job, &tag);
                if (result != AGXW_G17_JOB_SERVICE_PENDING)
                {
                    if (result == AGXW_G17_JOB_SERVICE_RETIRED)
                        (VOID)InterlockedIncrement(&St->DrawSettleHits);
                    break;
                }
            }
        }
        agxw_g17_stall_serviced(&St->Stall, Slot, headFence, result);
        if (result == AGXW_G17_JOB_SERVICE_PENDING)
        {
            AgxwG17rSyncFastPollLocked(St);
            break;
        }
        if (wasDraw && result == AGXW_G17_JOB_SERVICE_RETIRED)
        {
            uint64_t taStart = 0u, taEnd = 0u, fragStart = 0u, fragEnd = 0u;
            KeMemoryBarrier();
            if (agxw_g17_job_read_timestamps(vm->Job, headGen, &taStart, &taEnd,
                                             &fragStart, &fragEnd))
            {
                if (!headSlot->SplitTaRecorded && taStart != 0u && taEnd > taStart &&
                    (taEnd - taStart) < UINT64_C(0x100000000))
                {
                    (VOID)InterlockedIncrement64(&St->HwTaCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwTaTotalTicks, (LONG64)(taEnd - taStart));
                }
                if (fragStart != 0u && fragEnd > fragStart &&
                    (fragEnd - fragStart) < UINT64_C(0x100000000))
                {
                    (VOID)InterlockedIncrement64(&St->HwFragCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwFragTotalTicks,
                                                   (LONG64)(fragEnd - fragStart));
                }
                if (taEnd != 0u && fragStart > taEnd &&
                    (fragStart - taEnd) < UINT64_C(0x100000000))
                {
                    (VOID)InterlockedIncrement64(&St->HwTaToFragGapCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwTaToFragGapTotalTicks,
                                                   (LONG64)(fragStart - taEnd));
                }
                if (taStart != 0u && fragEnd > taStart &&
                    (fragEnd - taStart) < UINT64_C(0x100000000))
                {
                    (VOID)InterlockedIncrement64(&St->HwSpanCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwSpanTotalTicks,
                                                   (LONG64)(fragEnd - taStart));
                }
            }
        }
        if (wasCompute && result == AGXW_G17_JOB_SERVICE_RETIRED)
        {
            uint64_t cStart = 0u, cEnd = 0u;
            KeMemoryBarrier();
            if (agxw_g17_job_read_compute_timestamps(vm->Job, headGen, &cStart, &cEnd) &&
                cStart != 0u && cEnd > cStart && (cEnd - cStart) < UINT64_C(0x100000000))
            {
                (VOID)InterlockedIncrement64(&St->HwComputeCount);
                (VOID)InterlockedExchangeAdd64(&St->HwComputeTotalTicks, (LONG64)(cEnd - cStart));
            }
        }
        if (headSlot->PrimaryWrites != NULL && result >= 0)
        {
            const BOOLEAN retiredProven =
                vm->InflightCount > 1u
                    ? ((headSlot->Compute
                            ? agxw_g17_job_compute_generation_retired_proven(vm->Job, headGen)
                            : agxw_g17_job_generation_retired_proven(vm->Job, headGen)) != 0)
                    : (agxw_g17_job_retirement_proven(vm->Job) != 0);
            if (result != AGXW_G17_JOB_SERVICE_RETIRED || tag != headFence ||
                !retiredProven ||
                !NT_SUCCESS(AgxwPrimaryWritesCompleteLocked(St->Adapter, &headSlot->PrimaryWrites)))
                result = AGXW_G17_JOB_ERR_STATE;
        }
        f = agxw_vm_g17_fence_find(&St->Fences, headFence, Slot);
        if (result < 0)
        {
            if (St->InflightSlot == Slot)
                St->InflightSlot = 0u;
            vm->JobBroken = TRUE;
            AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_JOB_FAULTED, result,
                           AGXW_G17R_WHERE(Slot, vm->Context, 0),
                           ((ULONGLONG)vm->Job->trace.failed_stage << 32) | headFence);
            if (f != NULL)
                f->state = AGXW_VM_G17_FENCE_FAULTED; /* reported; everything else dropped */
            AgxwG17rLose(St, vm->Job, result); /* boot 2: the GPU off first */
            AgxwG17rDropOutstanding(St);
            return result;
        }
        /* RETIRED, or IDLE (nothing in flight after all): the generation is done. */
        if (result != AGXW_G17_JOB_SERVICE_RETIRED || tag != headFence)
            AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_ARGUMENT, result,
                           AGXW_G17R_WHERE(Slot, vm->Context, 0), (tag << 32) | headFence);
        if (f != NULL && headSlot->FinalInSubmit)
            f->state = AGXW_VM_G17_FENCE_RETIRED;
        if (headSlot->SubmitQpc != 0)
        {
            LARGE_INTEGER freq = {0};
            LARGE_INTEGER nowQpc = KeQueryPerformanceCounter(&freq);
            if (nowQpc.QuadPart > headSlot->SubmitQpc && freq.QuadPart > 0)
            {
                LONG64 deltaUs = ((nowQpc.QuadPart - headSlot->SubmitQpc) * 1000000ll) / freq.QuadPart;
                LONG curMax = InterlockedCompareExchange(&St->SubmitRetireMaxUs, 0, 0);
                (VOID)InterlockedIncrement64(&St->SubmitRetireCount);
                (VOID)InterlockedExchangeAdd64(&St->SubmitRetireTotalUs, deltaUs);
                if (deltaUs > (LONG64)curMax)
                    (VOID)InterlockedExchange(&St->SubmitRetireMaxUs,
                                              deltaUs > (LONG64)MAXLONG ? MAXLONG : (LONG)deltaUs);
                if (headSlot->FragQpc != 0 && nowQpc.QuadPart > headSlot->FragQpc)
                {
                    LONG64 fragUs = ((nowQpc.QuadPart - headSlot->FragQpc) * 1000000ll) / freq.QuadPart;
                    LONG64 lastIrq = InterlockedCompareExchange64(&St->LastIrqQpc, 0, 0);
                    (VOID)InterlockedIncrement64(&St->FragCount);
                    (VOID)InterlockedExchangeAdd64(&St->FragTotalUs, fragUs);
                    if (lastIrq > headSlot->FragQpc && lastIrq <= nowQpc.QuadPart)
                    {
                        LONG64 dbIrqUs = ((lastIrq - headSlot->FragQpc) * 1000000ll) / freq.QuadPart;
                        (VOID)InterlockedIncrement64(&St->FragDbToIrqCount);
                        (VOID)InterlockedExchangeAdd64(&St->FragDbToIrqTotalUs, dbIrqUs);
                    }
                }
            }
        }
        AgxwG17rVmPopInflight(vm);
        if (vm->InflightCount == 0u && St->InflightSlot == Slot)
            St->InflightSlot = 0u;
        retiredAny = TRUE;
        if (vm->Retired++ == 0u)
            AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                           AGXW_G17R_WHERE(Slot, vm->Context, 0),
                           ((ULONGLONG)vm->Job->generation << 32) | headFence);
    }
    if (retiredAny)
    {
        const LONG64 retiredTime = (LONG64)KeQueryInterruptTime();
        (VOID)InterlockedExchange64(&St->LastWorkTime, retiredTime);
        (VOID)InterlockedExchange64(&St->LastIdlePoll, retiredTime);
        (VOID)KeSetEvent(&St->WorkRetiredEvent, IO_NO_INCREMENT, FALSE);
        AgxwG17rSyncFastPollLocked(St);
    }
    if (vm->InflightCount > 0u)
    {
        if (St->SharedContext != 0u && St->PendingCount != 0u)
            return AgxwG17rRefillPipelineLocked(St, Slot);
        return 0;
    }
    if (St->SharedContext != 0u && St->PendingCount != 0u)
    {
        ULONG nextSlot = St->PendingQueue[St->PendingHead].Slot;
        BOOLEAN fastCrossVm = FALSE;
        if (nextSlot != 0u && nextSlot < AGXW_G17R_SLOTS && St->SharedObjectCount != 0u)
        {
            const AGXW_G17R_VM *nextVm = &St->Vm[nextSlot];
            fastCrossVm = nextVm->Assigned && nextVm->Published && !nextVm->Stale &&
                          !nextVm->JobBroken && nextVm->PoolsAliased &&
                          nextVm->ObjectsVerified &&
                          nextVm->VerifiedObjectCount == St->SharedObjectCount;
        }
        if (!DeferCrossVmDrain || fastCrossVm ||
            (nextSlot == Slot && St->SharedJobOwner == nextSlot &&
             St->ActiveSlot == nextSlot))
            return AgxwG17rDrainPendingLocked(St);
        /* Slow cross-VM pending submit (needs UAT rebind + full verification):
         * let AgxwG17RenderService notify job N's DMA_COMPLETED first so job N's
         * Node 0 busy interval is not inflated by slow UAT walks. */
        St->DeferredCrossVmDrain = TRUE;
        return 0;
    }
    while (vm->Pending != NULL && vm->PendingCount != 0u &&
           (!vm->Inflight ||
            (vm->InflightCount < AGXW_G17_JOB_MAX_INFLIGHT &&
             !AgxwPrimaryWritesHasStandardPrimary(vm->Pending[vm->PendingHead].PrimaryWrites) &&
             vm->Pending[vm->PendingHead].PrepPrimaryWrites == NULL &&
             !AgxwG17rVmHasStandardPrimaryInflight(vm) &&
             (vm->Pending[vm->PendingHead].Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE
                  ? (agxw_g17_job_can_pipeline_compute(vm->Job) != 0)
                  : (vm->Pending[vm->PendingHead].Header.cmd_type == NTASI_KMD_UAPI_CMD_RENDER &&
                     agxw_g17_job_can_pipeline(vm->Job, vm->Pending[vm->PendingHead].Payload,
                                               vm->Pending[vm->PendingHead].Bytes) != 0)))))
    {
        AGXW_G17R_PENDING_SUBMIT *p = &vm->Pending[vm->PendingHead];
        AGXW_PRIMARY_WRITE_SET *primaryWrites = p->PrimaryWrites;
        AGXW_PRIMARY_WRITE_SET *prepPrimary = p->PrepPrimaryWrites;
        const BOOLEAN wasPipelined = vm->InflightCount > 0u;
        const BOOLEAN pCompute = p->Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE;
        const BOOLEAN pFinal = p->FinalInSubmit;
        struct agxw_vm_g17_fence *f;
        BOOLEAN lost = FALSE;
        NTSTATUS status = STATUS_SUCCESS;

        p->PrimaryWrites = NULL;
        p->PrepPrimaryWrites = NULL;
        vm->PendingHead = (vm->PendingHead + 1u) % AGXW_G17R_PENDING;
        vm->PendingCount--;
        f = agxw_vm_g17_fence_find(&St->Fences, p->Fence, Slot);
        if (prepPrimary != NULL)
            status = AgxwPrimaryWritesValidateLocked(St->Adapter, prepPrimary, TRUE);
        if (NT_SUCCESS(status))
            status = AgxwG17rPublish(St, vm, Slot, &p->Header, &p->Attach, p->Payload, p->Bytes,
                                     pCompute ? &p->ComputeResourcePlan : NULL,
                                     pCompute ? NULL : &p->RenderResourcePlan, p->Fence,
                                     p->ContextId, primaryWrites, FALSE, pFinal, &lost);
        if (NT_SUCCESS(status))
        {
            if (prepPrimary != NULL)
                AgxwPrimaryWritesPublishedLocked(prepPrimary);
            if (f != NULL && pFinal)
                f->state = AGXW_VM_G17_FENCE_PUBLISHED;
            if (wasPipelined)
                (VOID)InterlockedIncrement(&St->PipelineHits);
            St->LastServiceDrainedPending = TRUE;
            continue;
        }
        /* An accepted packet the job could not run: report it as a fault (TDR)
         * rather than as work that ran. Terminal either way. */
        vm->JobBroken = TRUE;
        if (lost) AgxwPrimaryWritesQuarantineLocked(St->Adapter, &primaryWrites);
        else AgxwPrimaryWritesCancelLocked(St->Adapter, &primaryWrites);
        if (f != NULL)
            f->state = AGXW_VM_G17_FENCE_FAULTED;
        AgxwG17rLose(St, vm->Job, (LONG)status); /* boot 2: the GPU off first */
        AgxwG17rDropOutstanding(St);
        return lost ? AGXW_G17_JOB_ERR_FIRMWARE : AGXW_G17_JOB_ERR_STATE;
    }
    return 0;
}

/* Item 50, DeviceLock held: service whichever slot is currently running on the
 * shared job (or any legacy stand-in in-flight slot), draining the global FIFO
 * pending queue if idle. */
static int AgxwG17rServiceActiveLocked(AGXW_G17R_STATE *St, BOOLEAN DeferCrossVmDrain)
{
    if (St->InflightSlot != 0u)
        return AgxwG17rServiceSlotLocked(St, St->InflightSlot, DeferCrossVmDrain);
    if (St->SharedContext != 0u && St->PendingCount != 0u)
        return AgxwG17rDrainPendingLocked(St);
    for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
    {
        if (St->Vm[v].Inflight && St->Vm[v].Job != NULL)
            return AgxwG17rServiceSlotLocked(St, v, DeferCrossVmDrain);
    }
    return 0;
}

/* A9, DeviceLock held, after a service pass that did not lose the adapter.
 * The head is the oldest G17 fence not yet reported, queued, running, or
 * retired and waiting for its notify. One SERVICE / OK record for the first
 * pass after a job's journaled JOB_SUBMIT (proof that the poll runs after
 * the submit; written at once), and one SERVICE / STALL per threshold:
 * urgent, with the job trace refreshed and persisted, so both reach the
 * registry before a TDR at TdrDelay (2 s). Both records carry the same
 * status and detail encoding (agxw_agx3_boot.h). */
static VOID AgxwG17rStallLocked(AGXW_G17R_STATE *St)
{
    struct agxw_g17_stall_probe *p = &St->Stall;
    struct agxw_g17_stall_progress progress;
    struct agxw_g17_job *job;
    AGXW_G17R_VM *vm;
    uint32_t crossed, elapsedMs = 0;
    ULONG where;

    if (!p->armed || p->slot == 0u || p->slot >= AGXW_G17R_SLOTS)
        return;
    crossed = agxw_g17_stall_pass(p, KeQueryInterruptTime(), &elapsedMs);
    vm = &St->Vm[p->slot];
    job = vm->Job != NULL ? vm->Job : St->SharedJob;
    where = AGXW_G17R_WHERE(p->slot, vm->Context, p->fence);
    if (!vm->FirstPassJournaled && vm->Submits != 0u && vm->JournaledFence == p->fence)
    {
        vm->FirstPassJournaled = TRUE;
        agxw_g17_job_stall_progress(job, 0, &progress);
        AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_OK,
                       agxw_g17_ddi_stall_status(p, elapsedMs), where,
                       agxw_g17_ddi_stall_detail(&progress));
    }
    if (crossed == 0u)
        return;
    agxw_g17_job_stall_progress(job, 1, &progress);
    AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_STALL,
                   agxw_g17_ddi_stall_status(p, elapsedMs), where,
                   agxw_g17_ddi_stall_detail(&progress));
    /* AgxwJobTrace (FINAL snapshot = the state at the stall), the boot
     * trace and AgxwJobResult = the last service result. */
    if (job != NULL)
        AgxwG17rSchedulePersist(St, job, p->last_result);
}

/* DeviceLock held. A TDR with G17 work outstanding (AgxwG17RenderTimeout set
 * TimeoutPending): there is no G17 recovery. Stop both firmware CPUs, keep
 * everything, report nothing further. Every path that services a slot calls
 * this first (FAILURE-MODES-g17-compute.md N6 F110: the poll, and
 * DestroyDevice's wait), so nothing retires or is published between the
 * reset and the loss. TRUE when it consumed a pending TDR. */
static BOOLEAN AgxwG17rTakeTimeoutLocked(AGXW_G17R_STATE *St)
{
    struct agxw_g17_job *jobSnap;
    ULONG whereSnap;
    ULONGLONG detailSnap;

    if (InterlockedCompareExchange(&St->TimeoutPending, 0, 0) == 0)
        return FALSE;
    (VOID)InterlockedExchange(&St->TimeoutPending, 0);
    jobSnap = St->SharedJob;
    if (jobSnap == NULL && St->InflightSlot > 0u && St->InflightSlot < AGXW_G17R_SLOTS)
        jobSnap = St->Vm[St->InflightSlot].Job;
    whereSnap = (St->InflightSlot & 0xffu) | ((St->PendingCount & 0xffu) << 8) |
                ((St->Stall.armed ? 1u : 0u) << 16) | ((St->ActiveSlot & 0xffu) << 24);
    detailSnap = (ULONGLONG)(ULONG)InterlockedCompareExchange(&St->Outstanding, 0, 0) |
                 ((ULONGLONG)St->Stall.fence << 32);
    AgxwG17rRecord(St, AGXW_G17_DDI_RESET, AGXW_G17_REASON_TIMEOUT, STATUS_IO_TIMEOUT,
                   whereSnap, detailSnap);
    if (St->Boot->running && !St->Boot->faulted)
        agxw_g17_boot_fault(St->Boot, AGXW_G17_JOB_ERR_TIMEOUT, 0x544452u /* 'TDR' */);
    AgxwG17rDropOutstanding(St);
    AgxwG17rLose(St, jobSnap, AGXW_G17_JOB_ERR_TIMEOUT);
    return TRUE;
}

/* DeviceLock held. */
static VOID AgxwG17rServiceLocked(AGXW_G17R_STATE *St, BOOLEAN DeferCrossVmDrain)
{
    BOOLEAN busy = (St->InflightSlot != 0u || (St->SharedContext != 0u && St->PendingCount != 0u));

    if (AgxwG17rTakeTimeoutLocked(St))
        return;
    if (InterlockedCompareExchange(&St->Lost, 0, 0) != 0)
        return;
    if (St->Boot != NULL && St->Boot->current_effort != 0u)
    {
        ULONG cap = (ULONG)InterlockedCompareExchange(&St->ThermalEffortCap, 0, 0);
        if (cap < St->Boot->current_effort)
            (VOID)agxw_g17_boot_set_effort(St->Boot, cap);
    }
    for (ULONG v = 1; v < AGXW_G17R_SLOTS && !busy; v++)
        busy = St->Vm[v].Inflight && St->Vm[v].Job != NULL;
    if (!busy)
    {
        ULONGLONG now = KeQueryInterruptTime();
        ULONGLONG lastWork = (ULONGLONG)InterlockedCompareExchange64(&St->LastWorkTime, 0, 0);
        ULONGLONG lastIdle = (ULONGLONG)InterlockedCompareExchange64(&St->LastIdlePoll, 0, 0);

        /* Drop host effort floor back to 0 after IdleEffortHoldMs (default 120 ms
         * at Normal thermal level, capped to 32 ms when Warm/Hot/Critical)
         * of continuous GPU idle so GFX1 returns to P1/power-off when idle. */
        if (St->Boot != NULL && St->Boot->current_effort != 0u)
        {
            ULONG holdMs = St->IdleEffortHoldMs;
            if (InterlockedCompareExchange(&St->ThermalLevel, 0, 0) >= 1 && holdMs > 32u)
                holdMs = 32u;
            if (now >= lastWork && now - lastWork >= (ULONGLONG)holdMs * 10000ULL)
                (VOID)agxw_g17_boot_set_effort(St->Boot, 0u);
        }

        if (St->Boot->running && !St->Boot->faulted &&
            (AgxwG17IrqRingHasPending(St->Adapter) ||
             (St->IdleServiceMs != 0u &&
              now >= lastIdle &&
              now - lastIdle >= (ULONGLONG)St->IdleServiceMs * 10000u)))
        {
            int result = agxw_g17_boot_poll(St->Boot);

            (VOID)InterlockedExchange64(&St->LastIdlePoll, (LONG64)now);
            St->IdlePolls++;
            if (result != 0)
            {
                /* A recovery report or a crash with nothing in flight. */
                agxw_g17_boot_fault(St->Boot, result, 0x49444c45u /* 'IDLE' */);
                AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_JOB_FAULTED, result,
                               0, ((ULONGLONG)0x49444c45u << 32) | St->IdlePolls);
                AgxwG17rDropOutstanding(St);
                AgxwG17rLose(St, NULL, result);
                return;
            }
        }
    }
    else if (St->SharedContext != 0u)
    {
        if (AgxwG17rServiceActiveLocked(St, DeferCrossVmDrain) < 0)
            return;
    }
    else
    {
        /* Legacy stand-in multi-slot poll. */
        for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
        {
            if (AgxwG17rServiceSlotLocked(St, v, FALSE) < 0)
                return;
        }
    }
    /* Also with nothing running: a retired head still waiting for its
     * notify is the stall dxgkrnl sees. */
    AgxwG17rStallLocked(St);
}

/* DeviceLock held. Pops any DROP/STALE heads and returns TRUE with *HeadOut
 * populated when the ring head is ready for AGXW_VM_G17_REPORT_SEND. */
static BOOLEAN AgxwG17rNextReportableLocked(AGXW_G17R_STATE *St,
                                            struct agxw_vm_g17_fence *HeadOut,
                                            BOOLEAN *PoppedOut)
{
    PAGXW_ADAPTER adapter = St->Adapter;

    for (;;)
    {
        UINT completed = (UINT)InterlockedCompareExchange(&adapter->LastCompletedFence, 0, 0);
        uint32_t report = agxw_vm_g17_fence_report(&St->Fences, completed, HeadOut);
        if (report == AGXW_VM_G17_REPORT_DROP || report == AGXW_VM_G17_REPORT_STALE)
        {
            (VOID)agxw_vm_g17_fence_pop(&St->Fences, HeadOut->fence);
            AgxwG17rSyncOutstanding(St);
            if (PoppedOut != NULL)
                *PoppedOut = TRUE;
            if (report == AGXW_VM_G17_REPORT_STALE)
                AgxwG17rRecord(St, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_FENCE_REFUSED,
                               AGXW_G17_FENCE_STALE, HeadOut->slot,
                               ((ULONGLONG)completed << 32) | HeadOut->fence);
            continue;
        }
        if (report == AGXW_VM_G17_REPORT_SEND)
        {
            /* WDDM DMA_COMPLETED fences are cumulative: coalesce any contiguous
             * run of RETIRED (succeeded) heads so one DxgkCbSynchronizeExecution
             * + one DxgkCbQueueDpc completes the whole retired pipelined burst.
             * Faulted heads are never coalesced so their exact fence is reported. */
            if (HeadOut->state == AGXW_VM_G17_FENCE_RETIRED)
            {
                for (uint32_t k = 1u; k < St->Fences.count; k++)
                {
                    const struct agxw_vm_g17_fence *e =
                        &St->Fences.entries[(St->Fences.head + k) % AGXW_VM_G17_FENCES];
                    if (e->state != AGXW_VM_G17_FENCE_RETIRED ||
                        !agxw_vm_g17_fence_newer(e->fence, HeadOut->fence) ||
                        !agxw_vm_g17_fence_newer(e->fence, completed))
                        break;
                    *HeadOut = *e;
                }
            }
            return TRUE;
        }
        return FALSE;
    }
}

/* No lock held. Reports fences strictly in submission order, and only the
 * ring's head (the oldest outstanding G17 fence) when it is newer than every
 * fence dxgkrnl was already told completed (A8). Anything else is journaled
 * and popped without calling DxgkCbNotifyInterrupt. Returns TRUE when an
 * entry left the ring. Accepts an initial reportable head peeked under the
 * caller's DeviceLock to collapse 4 exclusive lock acquisitions down to 2. */
static BOOLEAN AgxwG17rNotifyHeads(AGXW_G17R_STATE *St, BOOLEAN HasInitialHead,
                                   const struct agxw_vm_g17_fence *InitialHead,
                                   BOOLEAN InitialPopped)
{
    PAGXW_ADAPTER adapter = St->Adapter;
    BOOLEAN popped = InitialPopped;
    BOOLEAN haveHead = HasInitialHead;
    struct agxw_vm_g17_fence head;

    if (haveHead && InitialHead != NULL)
        head = *InitialHead;
    else
        haveHead = FALSE;

    while (haveHead)
    {
        struct agxw_completion_notification n;
        struct agxw_vm_g17_fence nextHead;
        BOOLEAN nextHasHead = FALSE;
        BOOLEAN dpc = FALSE, dpcCalled = FALSE, subsumed = FALSE;
        NTSTATUS status;

        RtlZeroMemory(&n, sizeof(n));
        n.token = 1u; /* no G14 completion-store owner: the fence is the identity */
        n.submission_fence_id = head.fence;
        n.succeeded = head.state == AGXW_VM_G17_FENCE_RETIRED;
        n.fault = n.succeeded ? NTASI_AGX_QUEUE_FAULT_NONE : NTASI_AGX_QUEUE_FAULT_FIRMWARE;
        /* The same check again where it is atomic with LastCompletedFence:
         * a legacy terminal may have landed since the snapshot above.
         * Wave 4: when ExTryToAcquireFastMutex loses a transient collision with
         * CRTC_VSYNC (which holds the mutex for only a few us during DIRQL
         * DxgkCbSynchronizeExecution), retry briefly at PASSIVE_LEVEL (up to
         * 24 * 15 us = 360 us, matching AgxwDisplayVsyncWorker's 320 us window)
         * instead of dropping a retired fence onto the 50 ms watchdog. */
        {
            ULONG syncTry;
            for (syncTry = 0u; ; syncTry++)
            {
                subsumed = FALSE;
                status = AgxwCompletionNotifySchedulerEx(adapter, &n, &subsumed);
                if (status != STATUS_DEVICE_BUSY || syncTry >= 24u ||
                    adapter->Stopping || adapter->PnpRetainedStop || !adapter->Started)
                    break;
                KeStallExecutionProcessor(15u);
            }
        }
        if (NT_SUCCESS(status) && !subsumed)
        {
            dpcCalled = TRUE;
            dpc = AgxwCompletionQueueDpc(adapter);
        }
        if (!subsumed)
            AgxwG17rNoteNotify(St, status, dpcCalled, dpc, !n.succeeded);
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        if (St->Fences.count != 0u)
        {
            if (NT_SUCCESS(status))
            {
                BOOLEAN poppedBatch = FALSE;
                while (St->Fences.count != 0u)
                {
                    const struct agxw_vm_g17_fence *cur = &St->Fences.entries[St->Fences.head];
                    const UINT curFence = cur->fence;
                    if (n.succeeded)
                    {
                        if (cur->state != AGXW_VM_G17_FENCE_RETIRED)
                            break;
                        if (curFence != head.fence &&
                            !agxw_vm_g17_fence_newer(head.fence, curFence))
                            break;
                        (VOID)agxw_vm_g17_fence_pop(&St->Fences, curFence);
                        poppedBatch = TRUE;
                        if (curFence == head.fence)
                            break;
                    }
                    else
                    {
                        if (curFence != head.fence)
                            break;
                        (VOID)agxw_vm_g17_fence_pop(&St->Fences, curFence);
                        poppedBatch = TRUE;
                        break;
                    }
                }
                if (poppedBatch)
                {
                    AgxwG17rSyncOutstanding(St);
                    AgxwG17rSyncHeadNotifyLocked(St);
                    popped = TRUE;
                    if (St->Fences.count == 0u)
                        (VOID)InterlockedExchange(&St->JournalDirty, 1); /* quiescent: background flush */
                }
            }
            else if (St->Fences.entries[St->Fences.head].fence == head.fence ||
                     (n.succeeded &&
                      St->Fences.entries[St->Fences.head].state == AGXW_VM_G17_FENCE_RETIRED &&
                      agxw_vm_g17_fence_newer(head.fence,
                                              St->Fences.entries[St->Fences.head].fence)))
            {
                St->Fences.entries[St->Fences.head].notify_failed = 1;
                AgxwG17rSyncHeadNotifyLocked(St);
            }
        }
        if (NT_SUCCESS(status))
            nextHasHead = AgxwG17rNextReportableLocked(St, &nextHead, &popped);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (!NT_SUCCESS(status))
        {
            /* C4: retried at the next poll, never dropped. Journal once per fence.
             * Wave 4: arm the 250 us fast timer (ForceFast=TRUE) so an already-
             * retired fence never falls back to the 50 ms watchdog. */
            if (!head.notify_failed)
                AgxwG17rRecord(St, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_NOTIFY_FAILED, status,
                               head.slot, head.fence);
            (VOID)AgxwCompletionArmFastPoll(adapter);
            return popped;
        }
        if (subsumed)
        {
            AgxwG17rRecord(St, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_FENCE_REFUSED,
                           AGXW_G17_FENCE_SUBSUMED, head.slot,
                           ((ULONGLONG)(UINT)InterlockedCompareExchange(
                                &adapter->LastCompletedFence, 0, 0) << 32) |
                               head.fence);
        }
        else if (!n.succeeded ||
                 InterlockedCompareExchange(&St->FirstNotifyJournaled, 1, 0) == 0)
        {
            AgxwG17rRecord(St, AGXW_G17_DDI_NOTIFY,
                           n.succeeded ? AGXW_G17_REASON_OK : AGXW_G17_REASON_JOB_FAULTED,
                           status, head.slot, ((ULONGLONG)dpc << 32) | head.fence);
        }
        haveHead = nextHasHead;
        if (haveHead)
            head = nextHead;
    }
    return popped;
}

static BOOLEAN AgxwG17rNotify(AGXW_G17R_STATE *St, BOOLEAN HasInitialHead,
                              const struct agxw_vm_g17_fence *InitialHead,
                              BOOLEAN InitialPopped)
{
    /* CPU-completed fences held behind the fences just reported (A8) may go. */
    if (!AgxwG17rNotifyHeads(St, HasInitialHead, InitialHead, InitialPopped))
        return FALSE;
    (VOID)AgxwCompletionRetryLegacyNotification(St->Adapter);
    return TRUE;
}

_Use_decl_annotations_
VOID AgxwG17RenderService(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LARGE_INTEGER freq = {0}, start = {0};
    LONGLONG budget_ticks;
    UINT pass;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    start = KeQueryPerformanceCounter(&freq);
    {
        LONG64 irqQpc = InterlockedExchange64(&Adapter->G17LastIrqQpc, 0);
        if (irqQpc > 0)
            (VOID)InterlockedExchange64(&st->LastIrqQpc, irqQpc);
        if (irqQpc > 0 && start.QuadPart > irqQpc && freq.QuadPart > 0)
        {
            LONG64 irqUs = ((start.QuadPart - irqQpc) * 1000000ll) / freq.QuadPart;
            (VOID)InterlockedIncrement64(&st->IrqToSvcCount);
            (VOID)InterlockedExchangeAdd64(&st->IrqToSvcTotalUs, irqUs);
        }
    }
    budget_ticks = freq.QuadPart / 1000ll; /* 1 ms bounded burst-drain budget */
    {
        BOOLEAN retiredAny = FALSE;
        for (pass = 0u; pass < 8u; ++pass)
        {
            struct agxw_vm_g17_fence firstHead;
            BOOLEAN hasHead = FALSE;
            BOOLEAN droppedAny = FALSE;
            BOOLEAN drainedNewJob = FALSE;
            BOOLEAN deferredCrossVm = FALSE;
            BOOLEAN more_inflight;
            BOOLEAN notified = FALSE;

            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&Adapter->DeviceLock);
            st->LastServiceDrainedPending = FALSE;
            st->DeferredCrossVmDrain = FALSE;
            AgxwG17rServiceLocked(st, (BOOLEAN)(pass + 1u < 8u));
            drainedNewJob = st->LastServiceDrainedPending;
            deferredCrossVm = st->DeferredCrossVmDrain;
            hasHead = AgxwG17rNextReportableLocked(st, &firstHead, &droppedAny);
            more_inflight = st->InflightSlot != 0u ||
                            (st->SharedContext != 0u && st->PendingCount != 0u);
            ExReleasePushLockExclusive(&Adapter->DeviceLock);
            KeLeaveCriticalRegion();
            if (hasHead || droppedAny)
                notified = AgxwG17rNotify(st, hasHead, &firstHead, droppedAny);
            if (notified)
                retiredAny = TRUE;
            if (deferredCrossVm)
                continue;
            if (!notified || !more_inflight || budget_ticks <= 0)
                break;
            /* Skip the wasted pass=1 re-poll right after AgxwG17rDrainPendingLocked
             * doorbelled a fresh job unless an IRQ message already arrived. */
            if (drainedNewJob && !AgxwG17IrqRingHasPending(Adapter))
                break;
            {
                const LONGLONG elapsed =
                    KeQueryPerformanceCounter(NULL).QuadPart - start.QuadPart;
                if (elapsed <= 0 || elapsed >= budget_ticks)
                    break;
            }
        }
        /* Queue low-priority 1 Hz M5 SMC Tg04/TVD0 poll onto DelayedWorkQueue
         * so this priority-16 completion thread never blocks on SMC IOCTLs,
         * and smoothly pace sustained fanless GPU duty cycle at Critical (>= 93 C). */
        AgxwG17rQueueSmcThermal(st);
        if (retiredAny && InterlockedCompareExchange(&st->ThermalLevel, 0, 0) >= 3)
        {
            LARGE_INTEGER cool;
            cool.QuadPart = -20000ll;
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &cool);
        }
    }
    /* Pillar 1 / Wave 3: if drain_reports hit REPORT_LIMIT (128) on GFX (or
     * GFX1 channel 0 / heavily backed-up channel 1) or new IRQ messages landed
     * during notify, re-queue the completion worker immediately; if an inflight
     * job entered a no-IRQ phase, shorten the timer to 250 us. When fences
     * drain to zero, let the armed 50 ms timer silently demote to 250 ms in
     * AgxwCompletionHardwarePollTimer without waking the completion thread or
     * churning ExCancelTimer/ExSetTimer per frame. */
    if (AgxwG17IrqRingHasPending(Adapter) || agxw_g17_boot_reports_need_wake(st->Boot))
        (VOID)AgxwCompletionWakeFromG17Irq(Adapter);
    if (AgxwG17RenderNeedsTimerFastPoll(Adapter))
        (VOID)AgxwCompletionArmFastPoll(Adapter);
    else if (AgxwG17RenderNeedsFastPoll(Adapter))
        (VOID)AgxwCompletionArmPoll(Adapter);
    /* Urgent fault/refusal/job-trace persists run immediately; routine dirty
     * telemetry is offloaded to DelayedWorkQueue at the 1 s rate limit. */
    AgxwG17RenderFlushJournalDeferred(Adapter);
}

/* ---- TDR ------------------------------------------------------------------------------ */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderTimeout(PAGXW_ADAPTER Adapter, BOOLEAN Restart)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    /* Boot 2, H1 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md
     * H1-1..H1-4): nothing of ours calls this handler from an interrupt, DPC
     * or synchronized routine, and dxgkrnl is expected to call both TDR DDIs
     * at PASSIVE; that expectation is not established (no Microsoft
     * documentation or binary says so; the delta reader at 22fd4848, L-2). So
     * the handler assumes no IRQL: no branch entered above DISPATCH_LEVEL
     * takes the journal's spin lock (AgxwG17rRecord) or arms the poll
     * (KeSetTimer), since at DIRQL either would be an IRQL bugcheck or a hang.
     * At or below DISPATCH every branch records. */
    const KIRQL irql = KeGetCurrentIrql();
    const BOOLEAN journal = irql <= DISPATCH_LEVEL;

    if (st == NULL)
        return STATUS_SUCCESS;
    /* Ruling 10 (M4): the J813 unified owner has no GPU producer (its gate
     * refuses every submit), so nothing is on the firmware and a timeout
     * changes no session state. It is recorded and reported as success:
     * no TimeoutPending, no Lost, no fault, no poll armed. The deferred step
     * (AgxwG17rTakeTimeoutLocked: agxw_g17_boot_fault, cpu_stop_all) is never
     * armed, and AgxwG17RenderCpuAccessReadyLocked, which the CDD blt, the
     * snapshot refill, primary paging transfers and the unified stop's
     * stage 0 require, stays as it was.
     * First-draw experiment (FAILURE-MODES-first-draw-lift.md D1-D3): under
     * the lift submits reach the firmware, so the split path below applies. */
    if (AgxwIsUnifiedOwner(Adapter) && !Adapter->J813FirstDrawLift)
    {
        if (journal) /* H1-3 */
            AgxwG17rRecord(st, Restart ? AGXW_G17_DDI_RESTART : AGXW_G17_DDI_RESET,
                           AGXW_G17_REASON_TIMEOUT, STATUS_SUCCESS, 0,
                           (ULONGLONG)InterlockedCompareExchange(&st->Outstanding, 0, 0) |
                               ((ULONGLONG)InterlockedCompareExchange(&st->Lost, 0, 0) << 32));
        return STATUS_SUCCESS;
    }
    /* Boot 2 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md
     * T1-T8): the reset reports success only with the GPU off. Once it
     * returns, dxgkrnl treats every outstanding packet as finished with the
     * GPU and VidMm may move or free its memory, so the reset consumes the
     * TDR itself rather than leave it to the next poll.
     * - At PASSIVE it takes DeviceLock and runs the deferred step now
     *   (AgxwG17rTakeTimeoutLocked: the boot fault, then the halt, which
     *   confirms the GPU off or stops the system, then the drop and the
     *   loss). Every DeviceLock holder is bounded and none waits on dxgkrnl
     *   while holding it: notifications go out with it released.
     * - Entered above PASSIVE (which nothing shows dxgkrnl does; were it
     *   nested inside DxgkCbNotifyInterrupt, at DIRQL) it can take no lock
     *   and wait for nothing. A GPU that is already off (every fault
     *   reported since the halt) reports success at once; above DISPATCH it
     *   records and arms nothing, and only the interlocked TimeoutPending
     *   below may be set. One that may still run is a deliberate system
     *   stop.
     * - A session whose firmware never started has nothing to stop: as
     *   before, the next service step faults the session. */
    if (!Restart && InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0 &&
        st->Boot != NULL && st->Boot->attempted && st->Boot->trace.cpu_started_mask != 0u)
    {
        if (irql != PASSIVE_LEVEL)
        {
            /* H1-1: the line only where the lock may be taken; P3 names the
             * IRQL. At APC or DISPATCH it reaches only the journal's
             * in-memory ring: its registry flush is a queued work item that
             * cannot run before KeBugCheckEx, and km registers no bugcheck
             * callback, so the 'G17T' line survives only in a kernel memory
             * dump (the delta reader at 22fd4848, L-2). */
            if (journal)
                AgxwG17rRecord(st, AGXW_G17_DDI_RESET, AGXW_G17_REASON_TIMEOUT,
                               STATUS_INVALID_DEVICE_STATE, irql,
                               (ULONGLONG)InterlockedCompareExchange(&st->Outstanding, 0, 0) |
                                   ((ULONGLONG)InterlockedCompareExchange(&st->Lost, 0, 0) << 32));
            KeBugCheckEx(VIDEO_TDR_FAILURE, (ULONG_PTR)Adapter, AGXW_G17R_HALT_TDR_BUGCHECK, irql, 0u);
        }
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        (VOID)InterlockedExchange(&st->TimeoutPending, 1);
        (VOID)AgxwG17rTakeTimeoutLocked(st);
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
    }
    else if (!Restart && InterlockedCompareExchange(&st->Lost, 0, 0) == 0)
        (VOID)InterlockedExchange(&st->TimeoutPending, 1);
    /* H1-2: above DISPATCH, success over a GPU already off: nothing recorded
     * or armed; the branch above may have set TimeoutPending (an interlocked
     * flag, no lock). */
    if (!journal)
        return STATUS_SUCCESS;
    AgxwG17rRecord(st, Restart ? AGXW_G17_DDI_RESTART : AGXW_G17_DDI_RESET,
                   AGXW_G17_REASON_TIMEOUT, STATUS_SUCCESS, 0,
                   (ULONGLONG)InterlockedCompareExchange(&st->Outstanding, 0, 0) |
                       ((ULONGLONG)InterlockedCompareExchange(&st->Lost, 0, 0) << 32));
    (VOID)AgxwCompletionArmPoll(Adapter);
    return STATUS_SUCCESS;
}
