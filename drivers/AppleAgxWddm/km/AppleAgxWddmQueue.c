/* SPDX-License-Identifier: MIT */
/*
 * Persistent WDDM context queue backing.
 *
 * DeviceLock is held by agxw_context while create/destroy callbacks run.  The
 * helpers below therefore call the portable context-0 mapper directly rather
 * than recursively entering the public AgxwKernelUatMapPages wrappers.
 * Physical heap blocks outlive individual queues and are released only after
 * RTKit quiescence, matching agx_heap_set's reusable block ownership.
 */

#include "AppleAgxWddm.h"

#include "agx_submission_bindings.h"
#include "agx_submission_memory.h"
#include "agx_buffer_growth.h"
#include "agx_buffer_slot.h"
#include "agx_queue_tpc.h"
#include "agx_transport_commit.h"
#include "agx_vm_heap.h"
#include "agxw_completion.h"
#include "agxw_dma_copy.h"
#include "agxw_submit.h"
#include "agxw_tdr_policy.h"

#define AGXW_QUEUE_STATE_TAG 'SQGA'
#define AGXW_QUEUE_RUNTIME_TAG 'RQGA'
#define AGXW_QUEUE_JOURNAL_TAG 'JQGA'
#define AGXW_QUEUE_VM_HEAP_TAG 'VQGA'
#define AGXW_QUEUE_SUBMIT_TAG 'UQGA'
#define AGXW_QUEUE_WRITEBACK_TAG 'KQGA'
#define AGXW_QUEUE_READSET_TAG 'DQGA'
#define AGXW_QUEUE_GROWTH_TAG 'GQGA'
#define AGXW_QUEUE_WORKSPACE_TAG 'WQGA'
/*
 * Which site poisoned the queue backend, first-wins.
 *
 * A poisoned backend makes AgxwQueueCompletionStampViewLocked refuse every
 * completion drain, which the drain retries 256 times and then converts into
 * "the firmware is down" -- after which every CreateAllocation fails and no
 * D3D device can be created.  Dozens of places set this flag and none recorded
 * which, so the adapter died of a cause nothing named.  The site rides out in
 * the refusal status (bits 8..15); see AGXW_STATUS_QUEUE_BACKEND_BASE.
 */
volatile LONG gAgxwQueuePoisonSite;

#define AGXW_QUEUE_NOTE_POISON(target, site)                       \
    do {                                                           \
        (target)->Poisoned = TRUE;                                 \
        (void)InterlockedCompareExchange(                          \
            &gAgxwQueuePoisonSite, (LONG)(site), 0);               \
    } while (0)

#define AGXW_QUEUE_CONTEXT_DESTROY_POLL_LIMIT 200000u
#define AGXW_QUEUE_CONTEXT_DESTROY_STALL_USEC 1u
/* `.304` proved that a halted multi-pipe render can resume successfully yet
 * publish a sibling Flag before the timed-out pipe's Flag.  Exact same-record
 * progress refreshes a 200 ms monotonic inactivity window, but never the
 * independent one-second deadline (half the normal two-second dxgkrnl TDR).
 * Drain invocation counts are telemetry only because mailbox/doorbell churn
 * can run faster than the 10 ms poll.  Time never proves success; only the
 * exact timed-out Flag and target stamp do. */
#define AGXW_QUEUE_TIMEOUT_INACTIVITY_100NS UINT64_C(2000000)
#define AGXW_QUEUE_TIMEOUT_ABSOLUTE_100NS UINT64_C(10000000)
#define AGXW_QUEUE_PERSISTENT_GLOBAL_COUNT \
    (AGXW_QUEUE_OBJECT_COUNT + AGXW_QUEUE_BUFFER_OBJECT_COUNT)

C_ASSERT(AGXW_QUEUE_PERSISTENT_GLOBAL_COUNT == 21u);

/*
 * DxgkDdiCreateContext arrives through a deep dxgkrnl call chain.  Keeping
 * these bounded plan/view arrays as AgxwQueueCreate locals made clang-cl
 * reserve 0x850 bytes in that callback before the shared materializers added
 * their own frames.  ARM64 then raised PANIC_STACK_SWITCH as soon as the first
 * real user queue was created.  This workspace is transient, nonpaged, and
 * never published; all durable ownership remains in AGXW_QUEUE_RUNTIME.
 */
typedef struct _AGXW_QUEUE_CREATE_WORKSPACE {
    struct agxw_queue_object_spec
        Specs[AGXW_QUEUE_PERSISTENT_GLOBAL_COUNT];
    struct agxw_queue_object_view Views[AGXW_QUEUE_OBJECT_COUNT];
    struct agxw_queue_object_view
        BufferViews[AGXW_QUEUE_BUFFER_OBJECT_COUNT];
    struct agxw_queue_vm_object_spec
        BufferVmSpecs[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT];
    struct agxw_queue_vm_object_view
        BufferVmViews[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT];
    struct agxw_queue_object_spec
        EventSpecs[AGXW_QUEUE_EVENT_OBJECT_COUNT];
    struct agxw_queue_object_view
        EventViews[AGXW_QUEUE_EVENT_OBJECT_COUNT];
} AGXW_QUEUE_CREATE_WORKSPACE, *PAGXW_QUEUE_CREATE_WORKSPACE;

C_ASSERT(sizeof(AGXW_QUEUE_CREATE_WORKSPACE) <= 2048u);

typedef struct _AGXW_QUEUE_HEAP_BLOCK {
    AGXW_KERNEL_ALLOCATION Backing;
    uint64_t Dva;
    BOOLEAN Mapped;
} AGXW_QUEUE_HEAP_BLOCK, *PAGXW_QUEUE_HEAP_BLOCK;

typedef struct _AGXW_QUEUE_RUNTIME {
    struct ntasi_agx_heap_transaction Transaction;
    struct ntasi_agx_vm_heap_transaction BufferVmTransaction;
    struct agxw_queue_materialized Materialized;
    struct agxw_queue_buffer_materialized BufferMaterialized;
    struct ntasi_agx_buffer_growth_state BufferGrowth;
    struct ntasi_agx_buffer_slot_queue BufferSlot;
    struct ntasi_agx_queue_tpc_tracker Tpc;
    struct ntasi_agx_devctrl_destroy_transaction ContextDestroy;
    struct ntasi_agx_heap_garbage_snapshot ContextGarbage;
    struct _AGXW_QUEUE_VM_HEAP_RUNTIME *BufferVmRuntime;
    struct ntasi_agx_vm_heap_transaction_allocation
        GrowthAllocations[NTASI_AGX_HEAP_MAX_NODES];
    uint32_t GrowthAllocationCount;
    uint32_t QueueId;
    uint32_t QueueGeneration;
    uint32_t FirmwareQueueId;
    uint32_t VmId;
    uint64_t SubmissionCounter;
    uint64_t ReservedCounterEnd;
    uint64_t ReservedToken;
    BOOLEAN Published;
    BOOLEAN BufferVmPublished;
    BOOLEAN LedgerCreated;
    BOOLEAN FirmwareObserved;
    BOOLEAN DestroyAcknowledged;
    BOOLEAN ContextGarbageSnapshotted;
} AGXW_QUEUE_RUNTIME, *PAGXW_QUEUE_RUNTIME;

typedef struct _AGXW_QUEUE_EVENT_RUNTIME {
    struct ntasi_agx_heap_transaction Transaction;
    struct ntasi_agx_event_backing_config Config;
    BOOLEAN Published;
    BOOLEAN FirmwareObserved;
} AGXW_QUEUE_EVENT_RUNTIME, *PAGXW_QUEUE_EVENT_RUNTIME;

typedef struct _AGXW_QUEUE_VM_HEAP_BLOCK {
    AGXW_KERNEL_ALLOCATION Backing;
    uint64_t Dva;
    BOOLEAN Mapped;
} AGXW_QUEUE_VM_HEAP_BLOCK, *PAGXW_QUEUE_VM_HEAP_BLOCK;

typedef struct _AGXW_QUEUE_VM_HEAP_RUNTIME {
    struct ntasi_agx_vm_heap_set Set;
    AGXW_QUEUE_VM_HEAP_BLOCK
        Blocks[NTASI_AGX_VM_HEAP_CLASS_COUNT][NTASI_AGX_HEAP_MAX_BLOCKS];
    /* The DVA allocator belongs to the WDDM process, not to one D3DKMT
     * device/ASID. Device is only a replaceable live representative. During
     * root replacement the blocks are mirrored in every live process-root
     * mapper generation while VmHeaps[] keeps one logical runtime. */
    PAGXW_ADAPTER Adapter;
    PAGXW_DEVICE Device;
    HANDLE KmdProcess;
    ULONG Pasid;
    ULONG AliasCount;
    BOOLEAN Poisoned;
} AGXW_QUEUE_VM_HEAP_RUNTIME, *PAGXW_QUEUE_VM_HEAP_RUNTIME;

struct _AGXW_SUBMIT_BACKING {
    struct ntasi_agx_heap_transaction GlobalTransaction;
    struct ntasi_agx_vm_heap_transaction VmTransaction;
    struct ntasi_agx_vm_heap_transaction TpcVmTransaction;
    struct ntasi_agx_vm_heap_transaction_allocation TpcDetachedAllocation;
    struct ntasi_agx_submission_binding
        GlobalBindings[NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS];
    struct ntasi_agx_submission_indexed_binding
        VmBindings[NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS];
    struct ntasi_agx_submission_binding_set Bindings;
    struct ntasi_agx_submission_user_timestamps
        Timestamps[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    uint32_t SceneSlot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    struct ntasi_agx_submission_binding TpcBinding;
    PAGXW_QUEUE_VM_HEAP_RUNTIME VmRuntime;
    PAGXW_DEVICE Device;
    PAGXW_SUBMISSION_SHADOW_REFERENCE WritebackReferences;
    uint64_t *WritebackOrderPhysical;
    uint32_t WritebackCount;
    uint32_t WritebackCapacity;
    PAGXW_ALLOCATION PrimaryWriteAllocations[8];
    uint32_t PrimaryWriteCount;
    PAGXW_ALLOCATION PrimaryReadAllocations[8];
    uint32_t PrimaryReadCount;
    uint32_t DiagFullscreenRenderSerial;
    uint64_t DiagFullscreenTargetPhysical;
    PAGXW_SUBMISSION_SHADOW_REFERENCE ReadReferences;
    PAGXW_READ_RETENTION_SNAPSHOT ReadSnapshot;
    uint32_t ReadCount;
    uint32_t ReadCapacity;
    uint32_t GlobalCount;
    uint32_t VmCount;
    uint64_t SceneMask;
    uint64_t RebindMask;
    uint64_t SubmissionToken;
    uint64_t Token;
    uint32_t QueueId;
    uint32_t QueueGeneration;
    struct ntasi_agx_operation_transaction FirmwareOperation;
    BOOLEAN GlobalOpen;
    BOOLEAN VmOpen;
    BOOLEAN TpcVmOpen;
    BOOLEAN GlobalPublished;
    BOOLEAN VmPublished;
    BOOLEAN TpcVmPublished;
    BOOLEAN TpcDetachedValid;
    BOOLEAN TpcPrepared;
    BOOLEAN TpcPublished;
    BOOLEAN OperationPrepared;
    BOOLEAN WritebackDirty;
    BOOLEAN WritebackFinalized;
    BOOLEAN CompletionSucceeded;
    BOOLEAN WritebackGateOwned;
};

struct agxw_queue_operation_context {
    PAGXW_ADAPTER Adapter;
    NTSTATUS PlatformStatus;
};

static NTSTATUS AgxwQueueHeapFlushFirmwareCacheLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
static NTSTATUS AgxwQueueHeapEnsureNodeCapacityForSpecsLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_reads_(Count) const struct agxw_queue_object_spec *Specs,
    uint32_t Count);

/* Fixed-size history of cumulative counters. Sort by interrupt time and
 * subtract adjacent records to distinguish stalls from gradual load growth. */
typedef struct _AGXW_PROGRESS_SAMPLE {
    ULONGLONG Time100ns;
    ULONGLONG Submissions;
    ULONGLONG SubmitTicks;
    ULONGLONG ReadRanges;
    ULONGLONG Completions;
    ULONGLONG CompletionTicks;
    ULONGLONG Flips;
    ULONGLONG VsyncCallbacks;
    ULONGLONG Allocations;
    ULONGLONG LiveVms;
} AGXW_PROGRESS_SAMPLE;

struct _AGXW_QUEUE_BACKEND_STATE {
    struct ntasi_agx_queue_store SubmissionStore;
    struct ntasi_agx_buffer_slot_allocator BufferSlots;
    struct ntasi_agx_devctrl_destroy_transaction HeapFlushTransaction;
    struct ntasi_agx_heap_garbage_snapshot HeapFlushGarbage;
    struct agxw_powered_queue_ring PoweredQueues;
    PAGXW_QUEUE_RUNTIME Queues[AGXW_MAX_CONTEXTS];
    PAGXW_QUEUE_VM_HEAP_RUNTIME VmHeaps[AGXW_VM_CONTEXT_COUNT];
    PAGXW_SUBMIT_BACKING
        PendingBacking[NTASI_AGX_QUEUE_MAX_SUBMISSIONS];
    AGXW_QUEUE_HEAP_BLOCK
        Blocks[NTASI_AGX_HEAP_CLASS_COUNT][NTASI_AGX_HEAP_MAX_BLOCKS];
    PAGXW_QUEUE_EVENT_RUNTIME Events;
    /* Caller-owned atomic prepare scratch keeps the 10-KiB completion plan
     * off every kernel stack while QueueLock serializes its use. */
    struct agxw_completion_transaction CompletionScratch;
    uint64_t NextFirmwareQueueId;
    BOOLEAN HeapFlushGarbageSnapshotted;
    BOOLEAN Enabled;
    BOOLEAN Poisoned;
    /* Private, adapter-lifetime identity for a deferred Event TIMEOUT head.
     * This is intentionally outside AGXW_ADAPTER's frozen diagnostics ABI.
     * The fault plan itself is aborted on every wait, so queue/owner ledgers
     * remain freely revalidated by the next 10-ms completion poll. */
    uint8_t DeferredTimeoutMessage[NTASI_AGX_EVENT_MSG_SIZE];
    uint32_t DeferredTimeoutRptr;
    uint32_t DeferredTimeoutPollCount;
    uint32_t DeferredTimeoutIdlePollCount;
    BOOLEAN DeferredTimeoutActive;
    BOOLEAN DeferredTimeoutRecoveryComplete;
    uint32_t DeferredTimeoutQueueId;
    uint32_t DeferredTimeoutQueueGeneration;
    uint32_t DeferredTimeoutTargetStamp;
    uint8_t DeferredTimeoutEventSlot;
    uint8_t DeferredTimeoutPipe;
    uint64_t DeferredTimeoutToken;
    uint32_t DeferredTimeoutPipeTargetStamp[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t DeferredTimeoutPipeObservedStamp[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint8_t DeferredTimeoutPipeEventSlot[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint8_t DeferredTimeoutPipeMask;
    uint8_t DeferredTimeoutReachedPipeMask;
    uint64_t DeferredTimeoutRecoveryStart100ns;
    uint64_t DeferredTimeoutLastProgress100ns;
    uint32_t DeferredTimeoutDeferCount;
    uint32_t DeferredTimeoutSupersedeCount;
    uint32_t DeferredTimeoutExpireCount;
    uint32_t DeferredTimeoutMismatchCount;
    uint32_t DeferredTimeoutLastSlot;
    uint32_t DeferredTimeoutLastObservedStamp;
    uint32_t DeferredTimeoutLastTargetStamp;
    uint32_t DeferredTimeoutLastPipeObservedStamp[
        NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t DeferredTimeoutLastReachedPipeMask;
    uint32_t DeferredTimeoutRecoveryAttemptCount;
    uint32_t DeferredTimeoutRecoverySuccessCount;
    NTSTATUS DeferredTimeoutRecoveryLastStatus;
    BOOLEAN DeferredTimeoutRecoveryLastSucceeded;
    uint32_t DeferredTimeoutRecoveryLastHaltedAtEntry;
    uint32_t DeferredTimeoutRecoveryLastPollCount;
    uint64_t DeferredTimeoutRecoveryLastHaltCountAtEntry;
    uint64_t DeferredTimeoutRecoveryLastHaltCountAtExit;
    ULONGLONG NextProgress100ns;
    ULONG ProgressIndex;
    volatile LONG ProgressBusy;
    AGXW_PROGRESS_SAMPLE Progress[64];
};

static PAGXW_QUEUE_RUNTIME AgxwQueueSubmitRuntimeLocked(
    _In_ PAGXW_QUEUE_BACKEND_STATE State,
    _In_ const struct agxw_submit_transaction *Transaction);
static NTSTATUS AgxwQueueVmHeapReconcileStateLocked(
    _Inout_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime,
    _Inout_ PAGXW_USER_UAT_STATE State);

static VOID AgxwQueuePagesRelease(
    PAGXW_ADAPTER Adapter, PAGXW_KERNEL_ALLOCATION Allocation)
{
    AgxwBackingPoolReleaseKernelLocked(Adapter, Allocation);
}

static NTSTATUS AgxwQueuePagesAllocate(
    PAGXW_ADAPTER Adapter, SIZE_T Size, BOOLEAN Cached,
    PAGXW_KERNEL_ALLOCATION Allocation)
{
    return AgxwBackingPoolAllocateKernelLocked(
        Adapter, Size, Cached ? MmCached : MmNonCached,
        TRUE, Allocation);
}

static NTSTATUS AgxwQueueVmPagesAllocate(
    PAGXW_ADAPTER Adapter, SIZE_T Size,
    PAGXW_KERNEL_ALLOCATION Allocation)
{
    return AgxwBackingPoolAllocateKernelLocked(
        Adapter, Size, MmCached, FALSE, Allocation);
}

static const struct ntasi_agx_uat_prot *AgxwQueueVmHeapProtection(
    uint8_t Access)
{
    /* Exact Linux Asahi VM heap permissions from the proven AppleAgxGpu
     * platform: shared preemption pages are GPU+firmware RW via AttrIdx 2;
     * firmware-private pages are GPU inaccessible and firmware RW. */
    static const struct ntasi_agx_uat_prot gpu_shared_rw = {
        1u, 2u, 1u, 0u, 2u, 0u, 1u
    };
    static const struct ntasi_agx_uat_prot gpu_fw_private_rw = {
        1u, 0u, 1u, 1u, 0u, 0u, 1u
    };

    switch ((enum ntasi_agx_vm_heap_access)Access) {
    case NTASI_AGX_VM_HEAP_ACCESS_GPU_SHARED_RW:
        return &gpu_shared_rw;
    case NTASI_AGX_VM_HEAP_ACCESS_GPU_FW_PRIVATE_RW:
        return &gpu_fw_private_rw;
    default:
        return NULL;
    }
}

static BOOLEAN AgxwQueueVmHeapCpuCached(uint8_t Access)
{
    return Access == NTASI_AGX_VM_HEAP_ACCESS_GPU_SHARED_RW ||
           Access == NTASI_AGX_VM_HEAP_ACCESS_GPU_FW_PRIVATE_RW;
}

static NTSTATUS AgxwQueueVmHeapStatus(int Result)
{
    switch (Result) {
    case NTASI_AGX_VM_HEAP_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_VM_HEAP_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_VM_HEAP_ERR_CAPACITY:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_VM_HEAP_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case NTASI_AGX_VM_HEAP_ERR_HEAP:
    default:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
}

static NTSTATUS AgxwQueueVmHeapEnsureLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _Inout_ PAGXW_DEVICE Device,
    _Out_ PAGXW_QUEUE_VM_HEAP_RUNTIME *Runtime,
    _Out_opt_ ULONG *FailureStep)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_VM_HEAP_RUNTIME runtime;
    uint32_t heap_class;
    uint32_t vm_id;
    NTSTATUS status;

    if (Runtime != NULL)
        *Runtime = NULL;
    if (FailureStep != NULL)
        *FailureStep = 0u;
    if (Adapter == NULL || Device == NULL || Runtime == NULL ||
        Device->Magic != AGXW_DEVICE_MAGIC || Device->Adapter != Adapter ||
        Device->SystemDevice || Device->VmId == 0u ||
        Device->VmId >= AGXW_VM_CONTEXT_COUNT ||
        Adapter->UserDevices[Device->VmId] != Device ||
        Device->UserUatState == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        if (FailureStep != NULL)
            *FailureStep = 110u;
        return STATUS_INVALID_PARAMETER;
    }
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned) {
        if (FailureStep != NULL)
            *FailureStep = 111u;
        return STATUS_DEVICE_NOT_READY;
    }
    status = AgxwEnsureUserUatConfiguredLocked(Device);
    if (!NT_SUCCESS(status)) {
        if (FailureStep != NULL)
            *FailureStep = 112u;
        return status;
    }
    runtime = state->VmHeaps[Device->VmId];
    if (runtime != NULL) {
        if (runtime->Adapter != Adapter || runtime->Device == NULL ||
            runtime->AliasCount == 0u ||
            runtime->Poisoned || runtime->Device->Magic != AGXW_DEVICE_MAGIC ||
            runtime->Device->Adapter != Adapter ||
            runtime->KmdProcess != Device->KmdProcess ||
            runtime->Pasid != Device->Pasid) {
            if (FailureStep != NULL)
                *FailureStep = 113u;
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        status = AgxwQueueVmHeapReconcileStateLocked(
            runtime, Device->UserUatState);
        if (!NT_SUCCESS(status)) {
            if (FailureStep != NULL)
                *FailureStep = 118u;
            return status;
        }
        *Runtime = runtime;
        return STATUS_SUCCESS;
    }
    /* Multiple logical Vulkan devices in one WDDM process adopt the same
     * TTBR0. Reuse the one allocator for that process root; starting another
     * allocator at AGXW_VM_KERNEL_START would map its first backing over the
     * first device's live leaf and deterministically fail queue #2. */
    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        PAGXW_QUEUE_VM_HEAP_RUNTIME candidate = state->VmHeaps[vm_id];

        if (candidate == NULL)
            continue;
        if (candidate->Adapter != Adapter || candidate->Device == NULL ||
            candidate->AliasCount == 0u ||
            candidate->Poisoned ||
            candidate->Device->Magic != AGXW_DEVICE_MAGIC ||
            candidate->Device->Adapter != Adapter) {
            if (FailureStep != NULL)
                *FailureStep = 114u;
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        if (candidate->KmdProcess != Device->KmdProcess ||
            candidate->Pasid != Device->Pasid)
            continue;
        if (candidate->AliasCount == MAXULONG) {
            if (FailureStep != NULL)
                *FailureStep = 115u;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        status = AgxwQueueVmHeapReconcileStateLocked(
            candidate, Device->UserUatState);
        if (!NT_SUCCESS(status)) {
            if (FailureStep != NULL)
                *FailureStep = 119u;
            return status;
        }
        candidate->AliasCount++;
        state->VmHeaps[Device->VmId] = candidate;
        *Runtime = candidate;
        return STATUS_SUCCESS;
    }
    runtime = (PAGXW_QUEUE_VM_HEAP_RUNTIME)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*runtime), AGXW_QUEUE_VM_HEAP_TAG);
    if (runtime == NULL) {
        if (FailureStep != NULL)
            *FailureStep = 116u;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(runtime, sizeof(*runtime));
    status = AgxwQueueVmHeapStatus(ntasi_agx_vm_heap_set_init(
        &runtime->Set, AGXW_VM_KERNEL_START, AGXW_VM_ADDRESS_END));
    if (!NT_SUCCESS(status)) {
        if (FailureStep != NULL)
            *FailureStep = 117u;
        ExFreePoolWithTag(runtime, AGXW_QUEUE_VM_HEAP_TAG);
        return status;
    }
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
        for (heap_class = 0u;
             heap_class < NTASI_AGX_VM_HEAP_CLASS_COUNT; heap_class++)
            runtime->Set.heaps[heap_class].reserve_census = true;
    }
    runtime->Adapter = Adapter;
    runtime->Device = Device;
    runtime->KmdProcess = Device->KmdProcess;
    runtime->Pasid = Device->Pasid;
    runtime->AliasCount = 1u;
    AgxwUserUatStateMarkQueueReconciledLocked(Device->UserUatState);
    state->VmHeaps[Device->VmId] = runtime;
    *Runtime = runtime;
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwQueueVmHeapDeviceMatchesProcess(
    _In_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime, _In_ PAGXW_DEVICE Device)
{
    return Runtime != NULL && Runtime->Adapter != NULL &&
           Runtime->KmdProcess != NULL && Device != NULL &&
           Device->Magic == AGXW_DEVICE_MAGIC && !Device->SystemDevice &&
           Device->Adapter == Runtime->Adapter &&
           Device->KmdProcess == Runtime->KmdProcess &&
           Device->Pasid == Runtime->Pasid;
}

static BOOLEAN AgxwQueueVmHeapStateSeenBeforeLocked(
    _In_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime,
    _In_ PAGXW_USER_UAT_STATE State, uint32_t BeforeVmId)
{
    uint32_t vm_id;

    for (vm_id = 1u; vm_id < BeforeVmId; vm_id++) {
        PAGXW_DEVICE device = Runtime->Adapter->UserDevices[vm_id];

        if (AgxwQueueVmHeapDeviceMatchesProcess(Runtime, device) &&
            device->UserUatState == State)
            return TRUE;
    }
    return FALSE;
}

static NTSTATUS AgxwQueueVmHeapBlockMapAllGenerationsLocked(
    _Inout_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime,
    _In_ PAGXW_QUEUE_VM_HEAP_BLOCK Block,
    _In_ const struct ntasi_agx_uat_prot *Protection)
{
    uint32_t vm_id;
    NTSTATUS status = STATUS_SUCCESS;

    if (Runtime == NULL || Runtime->Adapter == NULL || Block == NULL ||
        Block->Backing.PhysicalPages == NULL ||
        Block->Backing.PageCount == 0u || Block->Dva == 0u ||
        Protection == NULL)
        return STATUS_INVALID_PARAMETER;
    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        PAGXW_DEVICE device = Runtime->Adapter->UserDevices[vm_id];
        PAGXW_USER_UAT_STATE generation;

        if (!AgxwQueueVmHeapDeviceMatchesProcess(Runtime, device))
            continue;
        generation = device->UserUatState;
        if (generation == NULL) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        if (!AgxwUserUatStateIsConfiguredLocked(generation))
            continue;
        if (!AgxwUserUatStateMatchesProcessLocked(
                generation, Runtime->Adapter,
                Runtime->KmdProcess, Runtime->Pasid)) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        if (AgxwQueueVmHeapStateSeenBeforeLocked(
                Runtime, generation, vm_id))
            continue;
        status = AgxwUserUatStateMapPagesLocked(
            generation, Block->Dva, Block->Backing.PhysicalPages,
            Block->Backing.PageCount, Protection);
        if (!NT_SUCCESS(status))
            break;
    }
    if (NT_SUCCESS(status))
        return STATUS_SUCCESS;

    /* The new DVA has not been published to firmware yet. Restore every
     * generation mapped by this attempt before returning the causal error. */
    while (vm_id > 1u) {
        PAGXW_DEVICE device;
        PAGXW_USER_UAT_STATE generation;
        NTSTATUS rollback;

        vm_id--;
        device = Runtime->Adapter->UserDevices[vm_id];
        if (!AgxwQueueVmHeapDeviceMatchesProcess(Runtime, device))
            continue;
        generation = device->UserUatState;
        if (!AgxwUserUatStateIsConfiguredLocked(generation) ||
            AgxwQueueVmHeapStateSeenBeforeLocked(
                Runtime, generation, vm_id))
            continue;
        rollback = AgxwUserUatStateUnmapPagesLocked(
            generation, Block->Dva, Block->Backing.PageCount);
        if (!NT_SUCCESS(rollback)) {
            AGXW_QUEUE_NOTE_POISON(Runtime, 1);
            AGXW_QUEUE_NOTE_POISON(Runtime->Adapter->QueueBackendState, 2);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    return status;
}

static NTSTATUS AgxwQueueVmHeapBlockUnmapAllGenerationsLocked(
    _Inout_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime,
    _In_ PAGXW_QUEUE_VM_HEAP_BLOCK Block,
    _In_ const struct ntasi_agx_uat_prot *Protection)
{
    uint32_t vm_id;
    NTSTATUS status = STATUS_SUCCESS;

    if (Runtime == NULL || Runtime->Adapter == NULL || Block == NULL ||
        Block->Backing.PhysicalPages == NULL ||
        Block->Backing.PageCount == 0u || Block->Dva == 0u ||
        Protection == NULL)
        return STATUS_INVALID_PARAMETER;
    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        PAGXW_DEVICE device = Runtime->Adapter->UserDevices[vm_id];
        PAGXW_USER_UAT_STATE generation;

        if (!AgxwQueueVmHeapDeviceMatchesProcess(Runtime, device))
            continue;
        generation = device->UserUatState;
        if (generation == NULL) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        if (!AgxwUserUatStateIsConfiguredLocked(generation))
            continue;
        if (!AgxwUserUatStateMatchesProcessLocked(
                generation, Runtime->Adapter,
                Runtime->KmdProcess, Runtime->Pasid)) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        if (AgxwQueueVmHeapStateSeenBeforeLocked(
                Runtime, generation, vm_id))
            continue;
        status = AgxwQueueVmHeapReconcileStateLocked(
            Runtime, generation);
        if (!NT_SUCCESS(status))
            break;
        status = AgxwUserUatStateUnmapPagesLocked(
            generation, Block->Dva, Block->Backing.PageCount);
        if (!NT_SUCCESS(status))
            break;
    }
    if (NT_SUCCESS(status))
        return STATUS_SUCCESS;

    /* No backing is released until every generation is unmapped. Restore the
     * prefix so a StopDevice/DestroyDevice retry sees the original invariant. */
    while (vm_id > 1u) {
        PAGXW_DEVICE device;
        PAGXW_USER_UAT_STATE generation;
        NTSTATUS rollback;

        vm_id--;
        device = Runtime->Adapter->UserDevices[vm_id];
        if (!AgxwQueueVmHeapDeviceMatchesProcess(Runtime, device))
            continue;
        generation = device->UserUatState;
        if (!AgxwUserUatStateIsConfiguredLocked(generation) ||
            AgxwQueueVmHeapStateSeenBeforeLocked(
                Runtime, generation, vm_id))
            continue;
        rollback = AgxwUserUatStateMapPagesLocked(
            generation, Block->Dva, Block->Backing.PhysicalPages,
            Block->Backing.PageCount, Protection);
        if (!NT_SUCCESS(rollback)) {
            AGXW_QUEUE_NOTE_POISON(Runtime, 3);
            AGXW_QUEUE_NOTE_POISON(Runtime->Adapter->QueueBackendState, 4);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    return status;
}

/* VidMm can replace a borrowed parent table after a queue block was mapped.
 * The heap allocator still owns the DVA/backing tuple, so reconcile that exact
 * tuple through the current process hierarchy before firmware publication.
 * A per-generation mutation serial makes the steady-state submit path O(1). */
static NTSTATUS AgxwQueueVmHeapReconcileStateLocked(
    _Inout_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime,
    _Inout_ PAGXW_USER_UAT_STATE State)
{
    uint32_t heap_class;
    uint32_t block_index;

    if (Runtime == NULL || Runtime->Adapter == NULL || State == NULL ||
        !AgxwUserUatStateMatchesProcessLocked(
            State, Runtime->Adapter, Runtime->KmdProcess, Runtime->Pasid))
        return STATUS_INVALID_PARAMETER;
    if (!AgxwUserUatStateNeedsQueueReconcileLocked(State))
        return STATUS_SUCCESS;

    for (heap_class = 0u; heap_class < NTASI_AGX_VM_HEAP_CLASS_COUNT;
         heap_class++) {
        const struct ntasi_agx_uat_prot *protection =
            AgxwQueueVmHeapProtection(Runtime->Set.info[heap_class].access);

        if (protection == NULL)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        for (block_index = 0u;
             block_index < NTASI_AGX_HEAP_MAX_BLOCKS; block_index++) {
            PAGXW_QUEUE_VM_HEAP_BLOCK block =
                &Runtime->Blocks[heap_class][block_index];
            NTSTATUS status;

            if (!block->Mapped)
                continue;
            if (block->Dva == 0u || block->Backing.PhysicalPages == NULL ||
                block->Backing.PageCount == 0u)
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            status = AgxwUserUatStateReconcilePagesLocked(
                State, block->Dva, block->Backing.PhysicalPages,
                block->Backing.PageCount, protection);
            if (!NT_SUCCESS(status))
                return status;
        }
    }
    AgxwUserUatStateMarkQueueReconciledLocked(State);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueFindProcessVmRuntimeLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE KmdProcess, ULONG Pasid,
    _Out_ PAGXW_QUEUE_VM_HEAP_RUNTIME *Runtime)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t vm_id;

    if (Runtime != NULL)
        *Runtime = NULL;
    if (Adapter == NULL || KmdProcess == NULL || Runtime == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL)
        return STATUS_SUCCESS;
    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        PAGXW_QUEUE_VM_HEAP_RUNTIME candidate = state->VmHeaps[vm_id];

        if (candidate == NULL)
            continue;
        if (candidate->Adapter != Adapter || candidate->Device == NULL ||
            candidate->AliasCount == 0u || candidate->Poisoned)
            return STATUS_DEVICE_HARDWARE_ERROR;
        if (candidate->KmdProcess != KmdProcess || candidate->Pasid != Pasid)
            continue;
        if (*Runtime != NULL && *Runtime != candidate)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        *Runtime = candidate;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueMapProcessRootGenerationLocked(
    PAGXW_ADAPTER Adapter, HANDLE KmdProcess, ULONG Pasid,
    PAGXW_USER_UAT_STATE State)
{
    PAGXW_QUEUE_VM_HEAP_RUNTIME runtime;
    uint32_t heap_class;
    uint32_t block_index;
    NTSTATUS status;

    if (!AgxwUserUatStateMatchesProcessLocked(
            State, Adapter, KmdProcess, Pasid))
        return STATUS_INVALID_PARAMETER;
    status = AgxwQueueFindProcessVmRuntimeLocked(
        Adapter, KmdProcess, Pasid, &runtime);
    if (!NT_SUCCESS(status) || runtime == NULL)
        return status;
    for (heap_class = 0u; heap_class < NTASI_AGX_VM_HEAP_CLASS_COUNT;
         heap_class++) {
        const struct ntasi_agx_uat_prot *protection =
            AgxwQueueVmHeapProtection(runtime->Set.info[heap_class].access);

        if (protection == NULL) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            block_index = 0u;
            goto rollback;
        }
        for (block_index = 0u; block_index < NTASI_AGX_HEAP_MAX_BLOCKS;
             block_index++) {
            PAGXW_QUEUE_VM_HEAP_BLOCK block =
                &runtime->Blocks[heap_class][block_index];

            if (!block->Mapped)
                continue;
            status = AgxwUserUatStateMapPagesLocked(
                State, block->Dva, block->Backing.PhysicalPages,
                block->Backing.PageCount, protection);
            if (!NT_SUCCESS(status))
                goto rollback;
        }
    }
    return STATUS_SUCCESS;

rollback:
    while (heap_class != 0u || block_index != 0u) {
        PAGXW_QUEUE_VM_HEAP_BLOCK block;

        if (block_index == 0u) {
            heap_class--;
            block_index = NTASI_AGX_HEAP_MAX_BLOCKS;
        }
        block_index--;
        block = &runtime->Blocks[heap_class][block_index];
        if (block->Mapped && !NT_SUCCESS(AgxwUserUatStateUnmapPagesLocked(
                State, block->Dva, block->Backing.PageCount))) {
            AGXW_QUEUE_NOTE_POISON(runtime, 5);
            AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 6);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueUnmapProcessRootGenerationLocked(
    PAGXW_ADAPTER Adapter, HANDLE KmdProcess, ULONG Pasid,
    PAGXW_USER_UAT_STATE State)
{
    PAGXW_QUEUE_VM_HEAP_RUNTIME runtime;
    uint32_t heap_class;
    uint32_t block_index;
    NTSTATUS status;

    if (!AgxwUserUatStateMatchesProcessLocked(
            State, Adapter, KmdProcess, Pasid))
        return STATUS_INVALID_PARAMETER;
    status = AgxwQueueFindProcessVmRuntimeLocked(
        Adapter, KmdProcess, Pasid, &runtime);
    if (!NT_SUCCESS(status) || runtime == NULL)
        return status;
    status = AgxwQueueVmHeapReconcileStateLocked(runtime, State);
    if (!NT_SUCCESS(status))
        return status;
    for (heap_class = 0u; heap_class < NTASI_AGX_VM_HEAP_CLASS_COUNT;
         heap_class++) {
        for (block_index = 0u; block_index < NTASI_AGX_HEAP_MAX_BLOCKS;
             block_index++) {
            PAGXW_QUEUE_VM_HEAP_BLOCK block =
                &runtime->Blocks[heap_class][block_index];

            if (!block->Mapped)
                continue;
            status = AgxwUserUatStateUnmapPagesLocked(
                State, block->Dva, block->Backing.PageCount);
            if (!NT_SUCCESS(status))
                goto rollback;
        }
    }
    return STATUS_SUCCESS;

rollback:
    while (heap_class != 0u || block_index != 0u) {
        const struct ntasi_agx_uat_prot *protection;
        PAGXW_QUEUE_VM_HEAP_BLOCK block;

        if (block_index == 0u) {
            heap_class--;
            block_index = NTASI_AGX_HEAP_MAX_BLOCKS;
        }
        block_index--;
        block = &runtime->Blocks[heap_class][block_index];
        if (!block->Mapped)
            continue;
        protection = AgxwQueueVmHeapProtection(
            runtime->Set.info[heap_class].access);
        if (protection == NULL ||
            !NT_SUCCESS(AgxwUserUatStateMapPagesLocked(
                State, block->Dva, block->Backing.PhysicalPages,
                block->Backing.PageCount, protection))) {
            AGXW_QUEUE_NOTE_POISON(runtime, 7);
            AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 8);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    return status;
}

static NTSTATUS AgxwQueueVmHeapProvisionLocked(
    _Inout_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime,
    _Inout_ struct ntasi_agx_vm_heap_transaction *Transaction)
{
    uint32_t count;
    uint32_t provisioned = 0u;
    NTSTATUS status = STATUS_SUCCESS;

    count = ntasi_agx_vm_heap_transaction_new_backing_count(
        &Runtime->Set, Transaction);
    while (provisioned < count) {
        struct ntasi_agx_vm_heap_backing_request request;
        PAGXW_QUEUE_VM_HEAP_BLOCK block;
        const struct ntasi_agx_uat_prot *protection;

        if (ntasi_agx_vm_heap_transaction_new_backing(
                &Runtime->Set, Transaction, provisioned, &request) !=
                NTASI_AGX_VM_HEAP_OK ||
            request.heap_class >= NTASI_AGX_VM_HEAP_CLASS_COUNT ||
            request.block_index >= NTASI_AGX_HEAP_MAX_BLOCKS ||
            request.size > MAXSIZE_T) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        block = &Runtime->Blocks[request.heap_class][request.block_index];
        protection = AgxwQueueVmHeapProtection(request.access);
        if (block->Mapped || block->Backing.Mdl != NULL ||
            protection == NULL ||
            !AgxwQueueVmHeapCpuCached(request.access)) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        status = AgxwQueueVmPagesAllocate(
            Runtime->Device->Adapter,
            (SIZE_T)request.size,
            &block->Backing);
        if (!NT_SUCCESS(status))
            break;
        block->Dva = request.dva;
        status = AgxwQueueVmHeapBlockMapAllGenerationsLocked(
            Runtime, block, protection);
        if (!NT_SUCCESS(status)) {
            if (Runtime->Poisoned) {
                /* A failed cross-generation rollback may have left a live
                 * leaf. Retain the backing and its DVA under the poisoned
                 * runtime; freeing it would turn the mapper failure into GPU
                 * use-after-free. */
                block->Mapped = TRUE;
                break;
            }
            block->Dva = 0u;
            AgxwQueuePagesRelease(
                Runtime->Device->Adapter, &block->Backing);
            break;
        }
        block->Mapped = TRUE;
        provisioned++;
    }
    if (NT_SUCCESS(status))
        return STATUS_SUCCESS;

    while (provisioned != 0u) {
        struct ntasi_agx_vm_heap_backing_request request;
        PAGXW_QUEUE_VM_HEAP_BLOCK block;
        const struct ntasi_agx_uat_prot *protection;
        NTSTATUS cleanup;

        provisioned--;
        if (ntasi_agx_vm_heap_transaction_new_backing(
                &Runtime->Set, Transaction, provisioned, &request) !=
            NTASI_AGX_VM_HEAP_OK) {
            AGXW_QUEUE_NOTE_POISON(Runtime, 9);
            continue;
        }
        block = &Runtime->Blocks[request.heap_class][request.block_index];
        protection = AgxwQueueVmHeapProtection(
            Runtime->Set.info[request.heap_class].access);
        cleanup = protection != NULL
                      ? AgxwQueueVmHeapBlockUnmapAllGenerationsLocked(
                            Runtime, block, protection)
                      : STATUS_DEVICE_CONFIGURATION_ERROR;
        if (!NT_SUCCESS(cleanup)) {
            AGXW_QUEUE_NOTE_POISON(Runtime, 10);
            continue;
        }
        block->Mapped = FALSE;
        block->Dva = 0u;
        AgxwQueuePagesRelease(
            Runtime->Device->Adapter, &block->Backing);
    }
    if (Runtime->Poisoned) {
        (void)ntasi_agx_vm_heap_transaction_abort(
            &Runtime->Set, Transaction);
        return status;
    }
    if (ntasi_agx_vm_heap_transaction_rollback(
            &Runtime->Set, Transaction) != NTASI_AGX_VM_HEAP_OK) {
        AGXW_QUEUE_NOTE_POISON(Runtime, 11);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    return status;
}

static NTSTATUS AgxwQueueVmHeapResolveLocked(
    _In_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime,
    _In_ const struct ntasi_agx_vm_heap_transaction_allocation *Allocation,
    _Out_ PVOID *CpuAddress)
{
    PAGXW_QUEUE_VM_HEAP_BLOCK block;
    uint64_t offset;

    if (Runtime == NULL || Allocation == NULL || CpuAddress == NULL ||
        Allocation->heap_class >= NTASI_AGX_VM_HEAP_CLASS_COUNT ||
        Allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS)
        return STATUS_INVALID_PARAMETER;
    *CpuAddress = NULL;
    block = &Runtime->Blocks[Allocation->heap_class]
                            [Allocation->allocation.block];
    if (!block->Mapped || block->Backing.CpuAddress == NULL ||
        Allocation->allocation.dva < block->Dva)
        return STATUS_INVALID_ADDRESS;
    offset = Allocation->allocation.dva - block->Dva;
    if (offset > block->Backing.Size ||
        Allocation->allocation.real_size > block->Backing.Size - offset)
        return STATUS_INVALID_ADDRESS;
    *CpuAddress = (uint8_t *)block->Backing.CpuAddress + (SIZE_T)offset;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueVmHeapFlushTransactionLocked(
    _In_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime,
    _In_ const struct ntasi_agx_vm_heap_transaction *Transaction)
{
    AGXW_DIRECT_FLUSH_RUN private_run;
    LARGE_INTEGER private_start;
    uint64_t shared_bytes = 0u;
    uint64_t shared_pages = 0u;
    uint64_t private_bytes = 0u;
    uint64_t private_pages = 0u;
    BOOLEAN measure;
    NTSTATUS status = STATUS_SUCCESS;
    NTSTATUS finish_status;
    uint32_t index;

    if (Runtime == NULL || Runtime->Adapter == NULL || Transaction == NULL ||
        Transaction->allocation_count > NTASI_AGX_VM_HEAP_MAX_ALLOCATIONS ||
        (Transaction->state != NTASI_AGX_VM_HEAP_TX_OPEN &&
         Transaction->state != NTASI_AGX_VM_HEAP_TX_PUBLISHED))
        return STATUS_INVALID_PARAMETER;
    measure = AgxwDiagnosticsCountersEnabled(Runtime->Adapter);
    private_start.QuadPart = 0;
    AgxwDirectFlushRunBeginAccounted(
        Runtime->Adapter, &private_run, FALSE,
        measure ? AgxwDirectFlushAccountingVmPrivate :
                  AgxwDirectFlushAccountingNone);
    for (index = 0u; index < Transaction->allocation_count; index++) {
        const struct ntasi_agx_vm_heap_transaction_allocation *allocation =
            &Transaction->allocations[index];
        PAGXW_QUEUE_VM_HEAP_BLOCK block;
        uint64_t first_page;
        uint64_t page_count;
        uint64_t allocation_bytes;
        uint64_t page;

        if (allocation->heap_class >= NTASI_AGX_VM_HEAP_CLASS_COUNT ||
            allocation->reserved != 0u ||
            allocation->allocation.token.reserved != 0u ||
            allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS ||
            allocation->allocation.real_size == 0u ||
            allocation->allocation.real_size > allocation->allocation.size ||
            (allocation->allocation.dva &
                 (NTASI_AGX_VM_HEAP_MIN_ALIGNMENT - 1u)) != 0u ||
            (allocation->allocation.size &
                 (NTASI_AGX_VM_HEAP_MIN_ALIGNMENT - 1u)) != 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        block = &Runtime->Blocks[allocation->heap_class]
                                [allocation->allocation.block];
        if (!block->Mapped || block->Backing.CpuAddress == NULL ||
            block->Backing.Mdl == NULL ||
            block->Backing.PhysicalPages == NULL ||
            block->Backing.CacheType != MmCached ||
            block->Backing.PageCount == 0u ||
            block->Backing.PageCount >
                UINT64_MAX / NTASI_AGX_BO_UAT_PAGE_SIZE ||
            block->Backing.Size !=
                block->Backing.PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE ||
            agxw_native_page_span(
                block->Dva, block->Backing.Size,
                allocation->allocation.dva,
                allocation->allocation.real_size,
                NTASI_AGX_BO_UAT_PAGE_SIZE,
                &first_page, &page_count) != AGXW_MEMORY_OK ||
            first_page > block->Backing.PageCount ||
            page_count > block->Backing.PageCount - first_page) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        allocation_bytes = page_count * NTASI_AGX_BO_UAT_PAGE_SIZE;
        if (allocation->heap_class == NTASI_AGX_VM_HEAP_GPU_SHARED) {
            if (UINT64_MAX - shared_bytes < allocation_bytes ||
                UINT64_MAX - shared_pages < page_count) {
                status = STATUS_INTEGER_OVERFLOW;
                break;
            }
            shared_bytes += allocation_bytes;
            shared_pages += page_count;
            continue;
        }
        if (allocation->heap_class != NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        if (private_start.QuadPart == 0 && measure)
            private_start = KeQueryPerformanceCounter(NULL);
        for (page = 0u; page < page_count; page++) {
            uint64_t physical =
                block->Backing.PhysicalPages[first_page + page];

            if (physical == 0u || physical >= (UINT64_C(1) << 48) ||
                (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                break;
            }
            status = AgxwDirectFlushRunAdd(
                Runtime->Adapter, &private_run,
                physical);
            if (!NT_SUCCESS(status))
                break;
        }
        if (!NT_SUCCESS(status))
            break;
        if (UINT64_MAX - private_bytes < allocation_bytes ||
            UINT64_MAX - private_pages < page_count) {
            status = STATUS_INTEGER_OVERFLOW;
            break;
        }
        private_bytes += allocation_bytes;
        private_pages += page_count;
    }
    finish_status = AgxwDirectFlushRunFinish(
        Runtime->Adapter, &private_run);
    if (NT_SUCCESS(status) && !NT_SUCCESS(finish_status))
        status = finish_status;
    KeMemoryBarrier();
    if (measure) {
        if (shared_pages != 0u) {
            (VOID)InterlockedIncrement64(
                &Runtime->Adapter->VmSharedPublishCalls);
            (VOID)InterlockedExchangeAdd64(
                &Runtime->Adapter->VmSharedPublishBytes,
                (LONG64)shared_bytes);
            (VOID)InterlockedExchangeAdd64(
                &Runtime->Adapter->VmSharedPublishPages,
                (LONG64)shared_pages);
        }
        if (private_pages != 0u) {
            LARGE_INTEGER private_end = KeQueryPerformanceCounter(NULL);

            (VOID)InterlockedIncrement64(
                &Runtime->Adapter->VmPrivateCleanCalls);
            (VOID)InterlockedExchangeAdd64(
                &Runtime->Adapter->VmPrivateCleanBytes,
                (LONG64)private_bytes);
            (VOID)InterlockedExchangeAdd64(
                &Runtime->Adapter->VmPrivateCleanPages,
                (LONG64)private_pages);
            if (private_start.QuadPart != 0 &&
                private_end.QuadPart >= private_start.QuadPart) {
                (VOID)InterlockedExchangeAdd64(
                    &Runtime->Adapter->VmPrivateCleanTicks,
                    private_end.QuadPart - private_start.QuadPart);
            }
        }
    }
    return status;
}

static NTSTATUS AgxwQueueBufferVmPrepareLocked(
    _Inout_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime,
    _In_reads_(AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT)
        const struct agxw_queue_vm_object_spec *Specs,
    _Inout_ struct ntasi_agx_vm_heap_transaction *Transaction)
{
    uint32_t index;
    NTSTATUS status;

    status = AgxwQueueVmHeapStatus(ntasi_agx_vm_heap_transaction_begin(
        &Runtime->Set, Transaction));
    if (!NT_SUCCESS(status))
        return status;
    for (index = 0u; index < AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT; index++) {
        struct ntasi_agx_vm_heap_transaction_allocation ignored;

        if (Specs[index].heap_class >= NTASI_AGX_VM_HEAP_CLASS_COUNT ||
            Specs[index].size == 0u || Specs[index].alignment == 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto rollback;
        }
        status = AgxwQueueVmHeapStatus(
            ntasi_agx_vm_heap_transaction_reserve(
                &Runtime->Set, Transaction,
                (enum ntasi_agx_vm_heap_class)Specs[index].heap_class,
                Specs[index].role, Specs[index].size,
                Specs[index].alignment, &ignored));
        if (!NT_SUCCESS(status))
            goto rollback;
    }
    status = AgxwQueueVmHeapProvisionLocked(Runtime, Transaction);
    return status;

rollback:
    if (ntasi_agx_vm_heap_transaction_rollback(
            &Runtime->Set, Transaction) != NTASI_AGX_VM_HEAP_OK) {
        AGXW_QUEUE_NOTE_POISON(Runtime, 12);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    return status;
}

static NTSTATUS AgxwQueueBufferVmViewLocked(
    _In_ PAGXW_QUEUE_VM_HEAP_RUNTIME Runtime,
    _In_ const struct ntasi_agx_vm_heap_transaction_allocation *Allocation,
    _In_ const struct agxw_queue_vm_object_spec *Spec,
    _Out_ struct agxw_queue_vm_object_view *View)
{
    PVOID cpu;
    NTSTATUS status;

    if (Allocation == NULL || Spec == NULL || View == NULL ||
        Allocation->role != Spec->role ||
        Allocation->heap_class != Spec->heap_class ||
        Allocation->allocation.real_size > MAXSIZE_T)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    status = AgxwQueueVmHeapResolveLocked(Runtime, Allocation, &cpu);
    if (!NT_SUCCESS(status))
        return status;
    RtlZeroMemory(View, sizeof(*View));
    View->dva = Allocation->allocation.dva;
    View->cpu = (uint8_t *)cpu;
    View->size = (SIZE_T)Allocation->allocation.real_size;
    View->role = Allocation->role;
    View->heap_class = Allocation->heap_class;
    View->instance = Spec->instance;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueBufferGrowthStatus(int Result)
{
    switch (Result) {
    case NTASI_AGX_BUFFER_GROWTH_OK:
    case NTASI_AGX_BUFFER_GROWTH_UNCHANGED:
        return STATUS_SUCCESS;
    case NTASI_AGX_BUFFER_GROWTH_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_BUFFER_GROWTH_ERR_RANGE:
        return STATUS_INTEGER_OVERFLOW;
    case NTASI_AGX_BUFFER_GROWTH_ERR_DIRTY:
        return STATUS_DATA_ERROR;
    case NTASI_AGX_BUFFER_GROWTH_ERR_STATE:
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

static NTSTATUS AgxwQueueTpcStatus(int Result)
{
    switch (Result) {
    case NTASI_AGX_QUEUE_TPC_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case NTASI_AGX_QUEUE_TPC_ERR_CAPACITY:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_QUEUE_TPC_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    case NTASI_AGX_QUEUE_TPC_ERR_STATE:
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

static NTSTATUS AgxwQueueKernelUatStatus(_In_ PAGXW_ADAPTER Adapter,
                                        int Result)
{
    switch (Result) {
    case AGXW_KERNEL_UAT_OK:
        return STATUS_SUCCESS;
    case AGXW_KERNEL_UAT_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_KERNEL_UAT_ERR_PLATFORM_UNAVAILABLE:
    case AGXW_KERNEL_UAT_ERR_NOT_CONFIGURED:
        return STATUS_DEVICE_NOT_READY;
    case AGXW_KERNEL_UAT_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case AGXW_KERNEL_UAT_ERR_CONFLICT:
        return STATUS_CONFLICTING_ADDRESSES;
    case AGXW_KERNEL_UAT_ERR_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case AGXW_KERNEL_UAT_ERR_PLATFORM:
        if (!NT_SUCCESS((NTSTATUS)Adapter->KernelUatMapper.platform_status))
            return (NTSTATUS)Adapter->KernelUatMapper.platform_status;
        return STATUS_UNSUCCESSFUL;
    case AGXW_KERNEL_UAT_ERR_ROLLBACK:
    case AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED:
        return STATUS_DEVICE_HARDWARE_ERROR;
    case AGXW_KERNEL_UAT_ERR_STATE:
    case AGXW_KERNEL_UAT_ERR_CORE:
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

static NTSTATUS AgxwQueueMapLocked(
    _Inout_ PAGXW_ADAPTER Adapter, uint64_t DeviceAddress,
    _In_reads_(PageCount) const uint64_t *PhysicalPages, SIZE_T PageCount,
    AGXW_KERNEL_PROTECTION Protection)
{
    const struct ntasi_agx_uat_prot *protection;
    struct ntasi_agx_uat_path_snapshot *journal;
    uint64_t length;
    int result;

    if (PhysicalPages == NULL || PageCount == 0u || PageCount > UINT32_MAX ||
        PageCount > MAXSIZE_T / sizeof(*journal) ||
        PageCount > UINT64_MAX / NTASI_AGX_UAT_PAGE_SIZE)
        return STATUS_INVALID_PARAMETER;
    length = (uint64_t)PageCount * NTASI_AGX_UAT_PAGE_SIZE;
    protection = agxw_kernel_policy_protection(Protection);
    if (protection == NULL ||
        !agxw_kernel_policy_validate(DeviceAddress, length, Protection))
        return STATUS_INVALID_ADDRESS;
    journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
        POOL_FLAG_PAGED, PageCount * sizeof(*journal),
        AGXW_QUEUE_JOURNAL_TAG);
    if (journal == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    result = agxw_kernel_uat_map_pages(
        &Adapter->KernelUatMapper, DeviceAddress, PhysicalPages,
        (uint32_t)PageCount, protection, journal, PageCount);
    ExFreePoolWithTag(journal, AGXW_QUEUE_JOURNAL_TAG);
    return AgxwQueueKernelUatStatus(Adapter, result);
}

static NTSTATUS AgxwQueueUnmapLocked(_Inout_ PAGXW_ADAPTER Adapter,
                                    uint64_t DeviceAddress,
                                    SIZE_T PageCount)
{
    struct ntasi_agx_uat_path_snapshot *journal;
    int result;

    if (PageCount == 0u || PageCount > UINT32_MAX ||
        PageCount > MAXSIZE_T / sizeof(*journal))
        return STATUS_INVALID_PARAMETER;
    journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
        POOL_FLAG_PAGED, PageCount * sizeof(*journal),
        AGXW_QUEUE_JOURNAL_TAG);
    if (journal == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    result = agxw_kernel_uat_unmap_pages(
        &Adapter->KernelUatMapper, DeviceAddress, (uint32_t)PageCount,
        journal, PageCount);
    ExFreePoolWithTag(journal, AGXW_QUEUE_JOURNAL_TAG);
    return AgxwQueueKernelUatStatus(Adapter, result);
}

static AGXW_KERNEL_PROTECTION AgxwQueueHeapProtection(uint8_t HeapClass)
{
    switch ((enum ntasi_agx_heap_class)HeapClass) {
    case NTASI_AGX_HEAP_PRIVATE:
        return AgxwKernelFwPrivateRw;
    case NTASI_AGX_HEAP_GPU_RO:
        return AgxwKernelGpuRoFwPrivateRw;
    case NTASI_AGX_HEAP_SHARED:
        return AgxwKernelFwSharedRw;
    case NTASI_AGX_HEAP_SHARED_RO:
        return AgxwKernelFwSharedRo;
    case NTASI_AGX_HEAP_GPU_SHARED:
        return AgxwKernelGpuFwSharedRw;
    default:
        return AgxwKernelProtectionCount;
    }
}

static NTSTATUS AgxwQueueProvisionNewBlocksLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct ntasi_agx_heap_transaction *Transaction)
{
    PAGXW_QUEUE_BACKEND_STATE state = Adapter->QueueBackendState;
    uint32_t new_count;
    uint32_t index;
    NTSTATUS status = STATUS_SUCCESS;

    new_count = ntasi_agx_heap_transaction_new_backing_count(
        Adapter->HeapSetState, Transaction);
    for (index = 0; index < new_count; index++) {
        struct ntasi_agx_heap_backing_request request;
        PAGXW_QUEUE_HEAP_BLOCK block;
        AGXW_KERNEL_PROTECTION protection;

        if (ntasi_agx_heap_transaction_new_backing(
                Adapter->HeapSetState, Transaction, index, &request) !=
                NTASI_AGX_HEAP_SET_OK ||
            request.heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            request.block_index >= NTASI_AGX_HEAP_MAX_BLOCKS) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        block = &state->Blocks[request.heap_class][request.block_index];
        if (block->Mapped || block->Backing.Mdl != NULL) {
            status = STATUS_OBJECT_NAME_COLLISION;
            break;
        }
        protection = AgxwQueueHeapProtection(request.heap_class);
        if (protection == AgxwKernelProtectionCount) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        status = AgxwQueuePagesAllocate(
            Adapter,
            (SIZE_T)request.size, request.cached ? TRUE : FALSE,
            &block->Backing);
        if (!NT_SUCCESS(status))
            break;
        block->Dva = request.dva;
        status = AgxwQueueMapLocked(
            Adapter, request.dva, block->Backing.PhysicalPages,
            block->Backing.PageCount, protection);
        if (!NT_SUCCESS(status)) {
            AgxwQueuePagesRelease(Adapter, &block->Backing);
            block->Dva = 0u;
            break;
        }
        block->Mapped = TRUE;
    }
    if (NT_SUCCESS(status))
        return STATUS_SUCCESS;

    /* Remove exactly the checkpoint suffix. If any UAT rollback fails, keep
     * the physical pages and open heap transaction owned by the runtime;
     * losing that evidence would permit a mapped block to be reused. */
    while (index != 0u) {
        struct ntasi_agx_heap_backing_request request;
        PAGXW_QUEUE_HEAP_BLOCK block;
        NTSTATUS cleanup;

        index--;
        if (ntasi_agx_heap_transaction_new_backing(
                Adapter->HeapSetState, Transaction, index, &request) !=
            NTASI_AGX_HEAP_SET_OK) {
            AGXW_QUEUE_NOTE_POISON(state, 13);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        block = &state->Blocks[request.heap_class][request.block_index];
        cleanup = AgxwQueueUnmapLocked(
            Adapter, block->Dva, block->Backing.PageCount);
        if (!NT_SUCCESS(cleanup)) {
            AGXW_QUEUE_NOTE_POISON(state, 14);
            return cleanup;
        }
        block->Mapped = FALSE;
        block->Dva = 0u;
        AgxwQueuePagesRelease(Adapter, &block->Backing);
    }
    if (ntasi_agx_heap_transaction_rollback(
            Adapter->HeapSetState, Transaction) != NTASI_AGX_HEAP_SET_OK) {
        AGXW_QUEUE_NOTE_POISON(state, 15);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    return status;
}

static NTSTATUS AgxwQueueRollbackOpenLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct ntasi_agx_heap_transaction *Transaction)
{
    uint32_t count;

    if (Transaction->state != NTASI_AGX_HEAP_TX_OPEN)
        return STATUS_INVALID_DEVICE_STATE;
    count = ntasi_agx_heap_transaction_new_backing_count(
        Adapter->HeapSetState, Transaction);
    while (count != 0u) {
        struct ntasi_agx_heap_backing_request request;
        PAGXW_QUEUE_HEAP_BLOCK block;
        NTSTATUS status;

        count--;
        if (ntasi_agx_heap_transaction_new_backing(
                Adapter->HeapSetState, Transaction, count, &request) !=
                NTASI_AGX_HEAP_SET_OK ||
            request.heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            request.block_index >= NTASI_AGX_HEAP_MAX_BLOCKS)
            return STATUS_DEVICE_HARDWARE_ERROR;
        block = &Adapter->QueueBackendState->Blocks[request.heap_class]
                                                    [request.block_index];
        if (!block->Mapped)
            continue;
        status = AgxwQueueUnmapLocked(
            Adapter, block->Dva, block->Backing.PageCount);
        if (!NT_SUCCESS(status))
            return status;
        block->Mapped = FALSE;
        block->Dva = 0u;
        AgxwQueuePagesRelease(Adapter, &block->Backing);
    }
    return ntasi_agx_heap_transaction_rollback(
               Adapter->HeapSetState, Transaction) ==
            NTASI_AGX_HEAP_SET_OK ?
        STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
}

static NTSTATUS AgxwQueueReserveLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_reads_(Count) const struct agxw_queue_object_spec *Specs,
    uint32_t Count,
    _Inout_ struct ntasi_agx_heap_transaction *Transaction)
{
    PAGXW_QUEUE_BACKEND_STATE state = Adapter->QueueBackendState;
    uint32_t index;
    NTSTATUS status;

    /* Queue and Event objects use the same fixed-node heaps as submission
     * backing. Private retirement stays quarantined until firmware drops its
     * cached pointers, so persistent reservations need the same pressure
     * flush and powered-queue eviction fallback as capacity tightens. */
    for (;;) {
        status = AgxwQueueHeapEnsureNodeCapacityForSpecsLocked(
            Adapter, Specs, Count);
        if (!NT_SUCCESS(status)) {
            if (state != NULL && state->PoweredQueues.count != 0u &&
                agxw_powered_queue_evict_oldest(
                    &state->PoweredQueues, Adapter->HeapSetState) ==
                    AGXW_QUEUE_OK) {
                NTSTATUS flush_status =
                    AgxwQueueHeapFlushFirmwareCacheLocked(Adapter);
                if (!NT_SUCCESS(flush_status))
                    return flush_status;
                continue;
            }
            return status;
        }

        if (ntasi_agx_heap_transaction_begin(
                Adapter->HeapSetState, Transaction) != NTASI_AGX_HEAP_SET_OK)
            return STATUS_INVALID_DEVICE_STATE;
        status = STATUS_SUCCESS;
        for (index = 0; index < Count; index++) {
            struct ntasi_agx_heap_transaction_allocation ignored;

            if (Specs[index].heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
                ntasi_agx_heap_transaction_reserve(
                    Adapter->HeapSetState, Transaction,
                    (enum ntasi_agx_heap_class)Specs[index].heap_class,
                    Specs[index].role, Specs[index].size,
                    Specs[index].alignment, &ignored) != NTASI_AGX_HEAP_SET_OK) {
                if (ntasi_agx_heap_transaction_rollback(
                        Adapter->HeapSetState, Transaction) !=
                    NTASI_AGX_HEAP_SET_OK) {
                    AGXW_QUEUE_NOTE_POISON(state, 16);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }
                if (state != NULL && state->PoweredQueues.count != 0u &&
                    agxw_powered_queue_evict_oldest(
                        &state->PoweredQueues, Adapter->HeapSetState) ==
                        AGXW_QUEUE_OK) {
                    NTSTATUS flush_status =
                        AgxwQueueHeapFlushFirmwareCacheLocked(Adapter);
                    if (!NT_SUCCESS(flush_status))
                        return flush_status;
                    status = STATUS_RETRY;
                    break;
                }
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        if (status == STATUS_RETRY)
            continue;
        break;
    }
    return AgxwQueueProvisionNewBlocksLocked(Adapter, Transaction);
}

static NTSTATUS AgxwQueueAllocationViewLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_heap_transaction_allocation *Allocation,
    uint8_t Pipe,
    _Out_ struct agxw_queue_object_view *View)
{
    PAGXW_QUEUE_HEAP_BLOCK block;
    uint64_t offset;

    if (Allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
        Allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS ||
        Allocation->allocation.real_size > MAXSIZE_T)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    block = &Adapter->QueueBackendState->Blocks[Allocation->heap_class]
                                                [Allocation->allocation.block];
    if (!block->Mapped || block->Backing.CpuAddress == NULL ||
        Allocation->allocation.dva < block->Dva)
        return STATUS_INVALID_DEVICE_STATE;
    offset = Allocation->allocation.dva - block->Dva;
    if (offset > block->Backing.Size ||
        Allocation->allocation.real_size > block->Backing.Size - offset)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    RtlZeroMemory(View, sizeof(*View));
    View->dva = Allocation->allocation.dva;
    View->cpu = (uint8_t *)block->Backing.CpuAddress + (SIZE_T)offset;
    View->size = (SIZE_T)Allocation->allocation.real_size;
    View->role = Allocation->role;
    View->heap_class = Allocation->heap_class;
    View->pipe = Pipe;
    return STATUS_SUCCESS;
}

static VOID AgxwQueueFlushTransactionLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_heap_transaction *Transaction)
{
    BOOLEAN flushed[NTASI_AGX_HEAP_CLASS_COUNT][NTASI_AGX_HEAP_MAX_BLOCKS];
    uint32_t index;

    RtlZeroMemory(flushed, sizeof(flushed));
    for (index = 0; index < Transaction->allocation_count; index++) {
        const struct ntasi_agx_heap_transaction_allocation *allocation =
            &Transaction->allocations[index];
        PAGXW_QUEUE_HEAP_BLOCK block;

        if (allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS ||
            flushed[allocation->heap_class][allocation->allocation.block])
            continue;
        block = &Adapter->QueueBackendState->Blocks[allocation->heap_class]
                                                    [allocation->allocation.block];
        if (block->Backing.Mdl != NULL &&
            block->Backing.CacheType == MmCached)
            /* Host-to-firmware DMA.  The shared AppleAgx heap publisher uses
             * FALSE here to write back CPU-authored WorkCommands and
             * microsequences before firmware follows their ring pointers.
             * TRUE is the opposite, firmware-to-host invalidation direction
             * and can leave the freshly materialized command invisible. */
            KeFlushIoBuffers(block->Backing.Mdl, FALSE, TRUE);
        flushed[allocation->heap_class][allocation->allocation.block] = TRUE;
    }
    KeMemoryBarrier();
}

/* A submission transaction writes a small set of command records into the
 * adapter-global cached heaps.  The general heap publisher above flushes each
 * touched backing block in full, which is appropriate for long-lived objects
 * whose exact dirty range is not retained.  Submission backing does retain
 * every allocation, so cleaning a complete 1-MiB PRIVATE/GPU_RO block for a
 * few pages of WorkCommands and microsequences is unnecessary.
 *
 * Stage exactly the native pages intersecting the caller-requested extent of
 * every cached allocation.  The materializer writes no bytes outside
 * real_size, and the page run deliberately rounds outward, so every authored
 * cache line is included.  Neighboring live allocations may share a boundary
 * page; cleaning that page is benign and the run de-duplicates it.
 *
 * Unlike the general helper, this can fail while constructing the temporary
 * page window.  Its sole caller is still before heap publication, queue arm,
 * and transport visibility, so returning the failure preserves the existing
 * transaction abort/rollback boundary. */
static NTSTATUS AgxwQueueFlushSubmissionTransactionLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_heap_transaction *Transaction)
{
    AGXW_DIRECT_FLUSH_RUN run;
    NTSTATUS status = STATUS_SUCCESS;
    NTSTATUS finish_status;
    uint32_t index;

    if (Adapter == NULL || Transaction == NULL ||
        Transaction->allocation_count >
            NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS ||
        (Transaction->state != NTASI_AGX_HEAP_TX_OPEN &&
         Transaction->state != NTASI_AGX_HEAP_TX_PUBLISHED))
        return STATUS_INVALID_PARAMETER;

    AgxwDirectFlushRunBeginAccounted(
        Adapter, &run, FALSE, AgxwDirectFlushAccountingNone);
    for (index = 0u; index < Transaction->allocation_count; index++) {
        const struct ntasi_agx_heap_transaction_allocation *allocation =
            &Transaction->allocations[index];
        PAGXW_QUEUE_HEAP_BLOCK block;
        uint64_t first_page;
        uint64_t page_count;
        uint64_t page;

        if (allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            allocation->reserved != 0u ||
            allocation->allocation.token.reserved != 0u ||
            allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS ||
            allocation->allocation.real_size == 0u ||
            allocation->allocation.real_size >
                allocation->allocation.size) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        block = &Adapter->QueueBackendState->Blocks[
            allocation->heap_class][allocation->allocation.block];
        if (!block->Mapped || block->Backing.CpuAddress == NULL ||
            agxw_native_page_cover(
                block->Dva, block->Backing.Size,
                allocation->allocation.dva,
                allocation->allocation.real_size,
                NTASI_AGX_BO_UAT_PAGE_SIZE,
                &first_page, &page_count) != AGXW_MEMORY_OK ||
            first_page > block->Backing.PageCount ||
            page_count > block->Backing.PageCount - first_page) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        if (block->Backing.CacheType != MmCached)
            continue;
        if (block->Backing.Mdl == NULL ||
            block->Backing.PhysicalPages == NULL ||
            block->Backing.PageCount == 0u ||
            block->Backing.PageCount >
                UINT64_MAX / NTASI_AGX_BO_UAT_PAGE_SIZE ||
            block->Backing.Size !=
                block->Backing.PageCount * NTASI_AGX_BO_UAT_PAGE_SIZE) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        for (page = 0u; page < page_count; page++) {
            uint64_t physical =
                block->Backing.PhysicalPages[first_page + page];

            if (physical == 0u || physical >= (UINT64_C(1) << 48) ||
                (physical & (NTASI_AGX_BO_UAT_PAGE_SIZE - 1u)) != 0u) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                break;
            }
            status = AgxwDirectFlushRunAdd(Adapter, &run, physical);
            if (!NT_SUCCESS(status))
                break;
        }
        if (!NT_SUCCESS(status))
            break;
    }
    finish_status = AgxwDirectFlushRunFinish(Adapter, &run);
    if (NT_SUCCESS(status) && !NT_SUCCESS(finish_status))
        status = finish_status;
    KeMemoryBarrier();
    return status;
}

static NTSTATUS AgxwQueueEnsureTvbLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_QUEUE_RUNTIME Runtime,
    uint32_t RequiredBlocks,
    _Out_ BOOLEAN *Grew)
{
    struct ntasi_agx_vm_heap_transaction *transaction = NULL;
    struct ntasi_agx_vm_heap_transaction_allocation allocation;
    struct ntasi_agx_buffer_growth_plan plan;
    struct ntasi_agx_buffer_growth_buffers buffers;
    struct agxw_queue_object_view info;
    struct agxw_queue_object_view control;
    PVOID page_list_cpu = NULL;
    PVOID block_list_cpu = NULL;
    BOOLEAN published = FALSE;
    BOOLEAN retained = FALSE;
    BOOLEAN idle;
    uint32_t retained_index = UINT32_MAX;
    int result;
    NTSTATUS status;

    if (Grew != NULL)
        *Grew = FALSE;
    if (Adapter == NULL || Runtime == NULL || Grew == NULL ||
        RequiredBlocks == 0u || !Runtime->Published ||
        !Runtime->BufferVmPublished || Runtime->BufferVmRuntime == NULL ||
        Runtime->BufferGrowth.faulted ||
        Runtime->BufferMaterialized.tvb_block_count !=
            Runtime->BufferGrowth.current_blocks)
        return STATUS_INVALID_PARAMETER;
    idle = Runtime->BufferSlot.active_scene_count == 0u ? TRUE : FALSE;
    result = ntasi_agx_buffer_growth_prepare(
        &Runtime->BufferGrowth, RequiredBlocks, &plan);
    if (result == NTASI_AGX_BUFFER_GROWTH_UNCHANGED)
        return STATUS_SUCCESS;
    status = AgxwQueueBufferGrowthStatus(result);
    if (!NT_SUCCESS(status))
        return status;
    if (Runtime->GrowthAllocationCount >= NTASI_AGX_HEAP_MAX_NODES) {
        (void)ntasi_agx_buffer_growth_abort(
            &Runtime->BufferGrowth, &plan);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    transaction = (struct ntasi_agx_vm_heap_transaction *)ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(*transaction), AGXW_QUEUE_GROWTH_TAG);
    if (transaction == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    RtlZeroMemory(transaction, sizeof(*transaction));
    status = AgxwQueueVmHeapStatus(ntasi_agx_vm_heap_transaction_begin(
        &Runtime->BufferVmRuntime->Set, transaction));
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxwQueueVmHeapStatus(ntasi_agx_vm_heap_transaction_reserve(
        &Runtime->BufferVmRuntime->Set, transaction,
        NTASI_AGX_VM_HEAP_GPU_SHARED,
        NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK, plan.allocation_size,
        NTASI_AGX_VM_HEAP_MIN_ALIGNMENT, &allocation));
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxwQueueVmHeapProvisionLocked(
        Runtime->BufferVmRuntime, transaction);
    if (!NT_SUCCESS(status))
        goto fail;
    if (transaction->allocation_count != 1u ||
        allocation.role != NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK ||
        allocation.heap_class != NTASI_AGX_VM_HEAP_GPU_SHARED ||
        allocation.allocation.real_size != plan.allocation_size) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    status = AgxwQueueVmHeapResolveLocked(
        Runtime->BufferVmRuntime,
        &Runtime->BufferVmTransaction.allocations[0], &page_list_cpu);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxwQueueVmHeapResolveLocked(
        Runtime->BufferVmRuntime,
        &Runtime->BufferVmTransaction.allocations[1], &block_list_cpu);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxwQueueAllocationViewLocked(
        Adapter,
        &Runtime->Transaction.allocations[AGXW_QUEUE_OBJECT_COUNT + 2u],
        AGXW_QUEUE_NO_PIPE, &info);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxwQueueAllocationViewLocked(
        Adapter,
        &Runtime->Transaction.allocations[AGXW_QUEUE_OBJECT_COUNT],
        AGXW_QUEUE_NO_PIPE, &control);
    if (!NT_SUCCESS(status))
        goto fail;
    RtlZeroMemory(&buffers, sizeof(buffers));
    buffers.page_list.data = (uint8_t *)page_list_cpu;
    buffers.page_list.size = (SIZE_T)Runtime->BufferVmTransaction
        .allocations[0].allocation.real_size;
    buffers.block_list.data = (uint8_t *)block_list_cpu;
    buffers.block_list.size = (SIZE_T)Runtime->BufferVmTransaction
        .allocations[1].allocation.real_size;
    buffers.info.data = info.cpu;
    buffers.info.size = info.size;
    buffers.block_control.data = control.cpu;
    buffers.block_control.size = control.size;
    buffers.info_shift =
        Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION
            ? NTASI_AGX_G13_BUFFER_INFO_SHIFT
            : 0u;

    status = AgxwQueueVmHeapFlushTransactionLocked(
        Runtime->BufferVmRuntime, transaction);
    if (!NT_SUCCESS(status))
        goto fail;
    if (ntasi_agx_vm_heap_transaction_publish(
            &Runtime->BufferVmRuntime->Set, transaction) !=
        NTASI_AGX_VM_HEAP_OK) {
        AGXW_QUEUE_NOTE_POISON(Runtime->BufferVmRuntime, 17);
        status = STATUS_DEVICE_HARDWARE_ERROR;
        goto fail;
    }
    published = TRUE;
    retained_index = Runtime->GrowthAllocationCount;
    Runtime->GrowthAllocations[retained_index] = allocation;
    Runtime->GrowthAllocationCount++;
    retained = TRUE;

    result = ntasi_agx_buffer_growth_write_lists(
        &Runtime->BufferGrowth, &plan, allocation.allocation.dva,
        &buffers);
    status = AgxwQueueBufferGrowthStatus(result);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxwQueueVmHeapFlushTransactionLocked(
        Runtime->BufferVmRuntime, &Runtime->BufferVmTransaction);
    if (!NT_SUCCESS(status))
        goto fail;
    result = ntasi_agx_buffer_growth_write_counters(
        &Runtime->BufferGrowth, &plan, &buffers, idle ? true : false);
    status = AgxwQueueBufferGrowthStatus(result);
    if (!NT_SUCCESS(status))
        goto fail;
    AgxwQueueFlushTransactionLocked(Adapter, &Runtime->Transaction);
    result = ntasi_agx_buffer_growth_publish(
        &Runtime->BufferGrowth, &plan);
    status = AgxwQueueBufferGrowthStatus(result);
    if (!NT_SUCCESS(status))
        goto fail;
    Runtime->BufferMaterialized.tvb_block_count =
        Runtime->BufferGrowth.current_blocks;
    RtlZeroMemory(transaction, sizeof(*transaction));
    ExFreePoolWithTag(transaction, AGXW_QUEUE_GROWTH_TAG);
    *Grew = TRUE;
    return STATUS_SUCCESS;

fail:
    if (Runtime->BufferGrowth.prepared) {
        if (Runtime->BufferGrowth.stage == 1u) {
            (void)ntasi_agx_buffer_growth_abort(
                &Runtime->BufferGrowth, &plan);
        } else {
            (void)ntasi_agx_buffer_growth_fail(
                &Runtime->BufferGrowth, &plan);
            AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 18);
        }
    }
    if (retained && Runtime->BufferGrowth.stage == 0u &&
        !Runtime->BufferGrowth.faulted) {
        if (ntasi_agx_vm_heap_allocation_retire(
                &Runtime->BufferVmRuntime->Set,
                &Runtime->GrowthAllocations[retained_index]) ==
            NTASI_AGX_VM_HEAP_OK) {
            RtlZeroMemory(
                &Runtime->GrowthAllocations[retained_index],
                sizeof(Runtime->GrowthAllocations[retained_index]));
            Runtime->GrowthAllocationCount--;
            retained = FALSE;
        } else {
            AGXW_QUEUE_NOTE_POISON(Runtime->BufferVmRuntime, 19);
            AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 20);
        }
    }
    if (transaction != NULL && !published &&
        transaction->state == NTASI_AGX_VM_HEAP_TX_OPEN) {
        if (ntasi_agx_vm_heap_transaction_abort(
                &Runtime->BufferVmRuntime->Set, transaction) !=
            NTASI_AGX_VM_HEAP_OK) {
            AGXW_QUEUE_NOTE_POISON(Runtime->BufferVmRuntime, 21);
            AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 22);
            status = STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    if (retained || Runtime->BufferGrowth.faulted)
        AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 23);
    if (transaction != NULL) {
        RtlZeroMemory(transaction, sizeof(*transaction));
        ExFreePoolWithTag(transaction, AGXW_QUEUE_GROWTH_TAG);
    }
    return status;
}

static NTSTATUS AgxwQueueGrowthRetireAllLocked(
    _Inout_ PAGXW_QUEUE_RUNTIME Runtime)
{
    while (Runtime->GrowthAllocationCount != 0u) {
        uint32_t index = Runtime->GrowthAllocationCount - 1u;

        if (Runtime->BufferVmRuntime == NULL ||
            ntasi_agx_vm_heap_allocation_retire(
                &Runtime->BufferVmRuntime->Set,
                &Runtime->GrowthAllocations[index]) !=
                NTASI_AGX_VM_HEAP_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        RtlZeroMemory(&Runtime->GrowthAllocations[index],
                      sizeof(Runtime->GrowthAllocations[index]));
        Runtime->GrowthAllocationCount--;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueReplayRetainedGrowthLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_QUEUE_RUNTIME Runtime)
{
    struct ntasi_agx_buffer_growth_buffers buffers;
    struct agxw_queue_object_view info;
    struct agxw_queue_object_view control;
    PVOID page_list_cpu = NULL;
    PVOID block_list_cpu = NULL;
    uint32_t index;
    NTSTATUS status;

    if (Adapter == NULL || Runtime == NULL ||
        Runtime->BufferVmRuntime == NULL)
        return STATUS_INVALID_PARAMETER;
    if (ntasi_agx_buffer_growth_init(
            &Runtime->BufferGrowth,
            NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS) !=
        NTASI_AGX_BUFFER_GROWTH_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    status = AgxwQueueVmHeapResolveLocked(
        Runtime->BufferVmRuntime,
        &Runtime->BufferVmTransaction.allocations[0], &page_list_cpu);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwQueueVmHeapResolveLocked(
        Runtime->BufferVmRuntime,
        &Runtime->BufferVmTransaction.allocations[1], &block_list_cpu);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwQueueAllocationViewLocked(
        Adapter,
        &Runtime->Transaction.allocations[AGXW_QUEUE_OBJECT_COUNT + 2u],
        AGXW_QUEUE_NO_PIPE, &info);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwQueueAllocationViewLocked(
        Adapter,
        &Runtime->Transaction.allocations[AGXW_QUEUE_OBJECT_COUNT],
        AGXW_QUEUE_NO_PIPE, &control);
    if (!NT_SUCCESS(status))
        return status;
    RtlZeroMemory(&buffers, sizeof(buffers));
    buffers.page_list.data = (uint8_t *)page_list_cpu;
    buffers.page_list.size = (SIZE_T)Runtime->BufferVmTransaction
        .allocations[0].allocation.real_size;
    buffers.block_list.data = (uint8_t *)block_list_cpu;
    buffers.block_list.size = (SIZE_T)Runtime->BufferVmTransaction
        .allocations[1].allocation.real_size;
    buffers.info.data = info.cpu;
    buffers.info.size = info.size;
    buffers.block_control.data = control.cpu;
    buffers.block_control.size = control.size;
    buffers.info_shift =
        Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION
            ? NTASI_AGX_G13_BUFFER_INFO_SHIFT
            : 0u;

    for (index = 0u; index < Runtime->GrowthAllocationCount; index++) {
        const struct ntasi_agx_vm_heap_transaction_allocation *allocation =
            &Runtime->GrowthAllocations[index];
        PAGXW_QUEUE_VM_HEAP_BLOCK block;
        struct ntasi_agx_buffer_growth_plan plan;
        uint32_t add_blocks;
        uint32_t target_blocks;
        uint64_t offset;
        uint64_t add_blocks_64;
        PVOID cpu;
        int result;

        if (allocation->role != NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK ||
            allocation->heap_class != NTASI_AGX_VM_HEAP_GPU_SHARED ||
            allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS ||
            allocation->allocation.real_size == 0u ||
            allocation->allocation.real_size %
                NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE != 0u)
            return STATUS_INVALID_DEVICE_STATE;
        add_blocks_64 = allocation->allocation.real_size /
            NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE;
        if (add_blocks_64 == 0u || add_blocks_64 > UINT32_MAX)
            return STATUS_INTEGER_OVERFLOW;
        add_blocks = (uint32_t)add_blocks_64;
        if (add_blocks > NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS -
                             Runtime->BufferGrowth.current_blocks)
            return STATUS_INVALID_DEVICE_STATE;
        target_blocks = Runtime->BufferGrowth.current_blocks + add_blocks;
        status = AgxwQueueVmHeapResolveLocked(
            Runtime->BufferVmRuntime, allocation, &cpu);
        if (!NT_SUCCESS(status))
            return status;
        block = &Runtime->BufferVmRuntime->Blocks[
            allocation->heap_class][allocation->allocation.block];
        if (!block->Mapped || block->Backing.Mdl == NULL ||
            allocation->allocation.dva < block->Dva)
            return STATUS_INVALID_DEVICE_STATE;
        offset = allocation->allocation.dva - block->Dva;
        if (offset > block->Backing.Size ||
            allocation->allocation.real_size > block->Backing.Size - offset)
            return STATUS_INVALID_DEVICE_STATE;
        RtlZeroMemory(cpu, (SIZE_T)allocation->allocation.real_size);
        KeMemoryBarrier();
        result = ntasi_agx_buffer_growth_prepare(
            &Runtime->BufferGrowth, target_blocks, &plan);
        if (result != NTASI_AGX_BUFFER_GROWTH_OK)
            return AgxwQueueBufferGrowthStatus(result);
        result = ntasi_agx_buffer_growth_write_lists(
            &Runtime->BufferGrowth, &plan,
            allocation->allocation.dva, &buffers);
        if (result != NTASI_AGX_BUFFER_GROWTH_OK)
            return AgxwQueueBufferGrowthStatus(result);
        status = AgxwQueueVmHeapFlushTransactionLocked(
            Runtime->BufferVmRuntime, &Runtime->BufferVmTransaction);
        if (!NT_SUCCESS(status))
            return status;
        result = ntasi_agx_buffer_growth_write_counters(
            &Runtime->BufferGrowth, &plan, &buffers, true);
        if (result != NTASI_AGX_BUFFER_GROWTH_OK)
            return AgxwQueueBufferGrowthStatus(result);
        AgxwQueueFlushTransactionLocked(Adapter, &Runtime->Transaction);
        result = ntasi_agx_buffer_growth_publish(
            &Runtime->BufferGrowth, &plan);
        if (result != NTASI_AGX_BUFFER_GROWTH_OK)
            return AgxwQueueBufferGrowthStatus(result);
    }
    Runtime->BufferMaterialized.tvb_block_count =
        Runtime->BufferGrowth.current_blocks;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueTpcShutdownCollectLocked(
    _Inout_ PAGXW_QUEUE_RUNTIME Runtime)
{
    struct ntasi_agx_vm_heap_transaction_allocation allocation;
    int result;

    result = ntasi_agx_queue_tpc_shutdown(&Runtime->Tpc);
    if (result != NTASI_AGX_QUEUE_TPC_OK)
        return AgxwQueueTpcStatus(result);
    for (;;) {
        result = ntasi_agx_queue_tpc_retirement_peek(
            &Runtime->Tpc, &allocation);
        if (result == NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND)
            break;
        if (result != NTASI_AGX_QUEUE_TPC_OK ||
            Runtime->BufferVmRuntime == NULL)
            return STATUS_DEVICE_HARDWARE_ERROR;
        if (ntasi_agx_vm_heap_allocation_retire(
                &Runtime->BufferVmRuntime->Set, &allocation) !=
            NTASI_AGX_VM_HEAP_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        result = ntasi_agx_queue_tpc_retirement_confirm(
            &Runtime->Tpc, &allocation);
        if (result != NTASI_AGX_QUEUE_TPC_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
    }
    return ntasi_agx_queue_tpc_drained(&Runtime->Tpc) ?
        STATUS_SUCCESS : STATUS_DEVICE_BUSY;
}

static NTSTATUS AgxwQueueEnsureEventsLocked(_Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state = Adapter->QueueBackendState;
    PAGXW_QUEUE_EVENT_RUNTIME runtime;
    struct agxw_queue_object_spec specs[AGXW_QUEUE_EVENT_OBJECT_COUNT];
    struct agxw_queue_object_view views[AGXW_QUEUE_EVENT_OBJECT_COUNT];
    uint32_t index;
    NTSTATUS status;

    if (state->Events != NULL && state->Events->Published)
        return STATUS_SUCCESS;
    if (state->Events != NULL)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = (PAGXW_QUEUE_EVENT_RUNTIME)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*runtime), AGXW_QUEUE_RUNTIME_TAG);
    if (runtime == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(runtime, sizeof(*runtime));
    state->Events = runtime;
    agxw_queue_event_plan_build(specs);
    status = AgxwQueueReserveLocked(
        Adapter, specs, AGXW_QUEUE_EVENT_OBJECT_COUNT,
        &runtime->Transaction);
    if (!NT_SUCCESS(status))
        goto fail;
    for (index = 0; index < AGXW_QUEUE_EVENT_OBJECT_COUNT; index++) {
        status = AgxwQueueAllocationViewLocked(
            Adapter, &runtime->Transaction.allocations[index],
            AGXW_QUEUE_NO_PIPE, &views[index]);
        if (!NT_SUCCESS(status))
            goto abort;
    }
    if (agxw_queue_event_materialize(views, &runtime->Config) !=
        AGXW_QUEUE_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto abort;
    }
    AgxwQueueFlushTransactionLocked(Adapter, &runtime->Transaction);
    if (ntasi_agx_heap_transaction_publish(
            Adapter->HeapSetState, &runtime->Transaction) !=
        NTASI_AGX_HEAP_SET_OK) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto abort;
    }
    runtime->Published = TRUE;
    return STATUS_SUCCESS;

abort:
    if (runtime->Transaction.state == NTASI_AGX_HEAP_TX_OPEN &&
        ntasi_agx_heap_transaction_abort(
            Adapter->HeapSetState, &runtime->Transaction) !=
            NTASI_AGX_HEAP_SET_OK) {
        AGXW_QUEUE_NOTE_POISON(state, 24);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
fail:
    if (runtime->Transaction.state == NTASI_AGX_HEAP_TX_OPEN) {
        /* Provision rollback could not complete. Keep exact ownership for
         * stop-time diagnosis; no later context is permitted. */
        AGXW_QUEUE_NOTE_POISON(state, 25);
        return status;
    }
    state->Events = NULL;
    RtlZeroMemory(runtime, sizeof(*runtime));
    ExFreePoolWithTag(runtime, AGXW_QUEUE_RUNTIME_TAG);
    return status;
}

static NTSTATUS AgxwQueueRuntimeAbortLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _Inout_ PAGXW_QUEUE_RUNTIME Runtime)
{
    NTSTATUS status = STATUS_SUCCESS;
    int result;

    result = ntasi_agx_buffer_slot_queue_shutdown(&Runtime->BufferSlot);
    if (result != NTASI_AGX_BUFFER_SLOT_OK)
        status = result == NTASI_AGX_BUFFER_SLOT_ERR_BUSY ?
            STATUS_DEVICE_BUSY : STATUS_INVALID_DEVICE_STATE;

    if (!NT_SUCCESS(AgxwQueueTpcShutdownCollectLocked(Runtime)) &&
        NT_SUCCESS(status))
        status = STATUS_DEVICE_BUSY;

    if (Runtime->GrowthAllocationCount != 0u &&
        !NT_SUCCESS(AgxwQueueGrowthRetireAllLocked(Runtime)) &&
        NT_SUCCESS(status))
        status = STATUS_DEVICE_HARDWARE_ERROR;

    if (Runtime->BufferVmRuntime != NULL) {
        if (Runtime->BufferVmTransaction.state ==
            NTASI_AGX_VM_HEAP_TX_OPEN)
            result = ntasi_agx_vm_heap_transaction_abort(
                &Runtime->BufferVmRuntime->Set,
                &Runtime->BufferVmTransaction);
        else if (Runtime->BufferVmTransaction.state ==
                 NTASI_AGX_VM_HEAP_TX_PUBLISHED)
            result = ntasi_agx_vm_heap_transaction_retire(
                &Runtime->BufferVmRuntime->Set,
                &Runtime->BufferVmTransaction);
        else
            result = NTASI_AGX_VM_HEAP_OK;
        if (result != NTASI_AGX_VM_HEAP_OK) {
            AGXW_QUEUE_NOTE_POISON(Runtime->BufferVmRuntime, 26);
            if (NT_SUCCESS(status))
                status = STATUS_DEVICE_HARDWARE_ERROR;
        } else {
            Runtime->BufferVmPublished = FALSE;
        }
    }

    if (Runtime->Transaction.state == NTASI_AGX_HEAP_TX_OPEN)
        result = ntasi_agx_heap_transaction_abort(
            Adapter->HeapSetState, &Runtime->Transaction);
    else if (Runtime->Transaction.state == NTASI_AGX_HEAP_TX_PUBLISHED)
        result = ntasi_agx_heap_transaction_discard_unobserved(
            Adapter->HeapSetState, &Runtime->Transaction);
    else
        result = NTASI_AGX_HEAP_SET_OK;
    if (result != NTASI_AGX_HEAP_SET_OK && NT_SUCCESS(status))
        status = STATUS_DEVICE_HARDWARE_ERROR;
    if (result == NTASI_AGX_HEAP_SET_OK)
        Runtime->Published = FALSE;
    return status;
}

static int32_t AgxwQueueCreateResult(
    PAGXW_ADAPTER Adapter, ULONG Step, NTSTATUS Status)
{
    /* Sticky failure evidence: a later successful queue must not erase the
     * exact stage/status of the failing sibling device before agx-probe can
     * sample it. Adapter initialization supplies the all-zero no-failure
     * state. */
    if (Adapter != NULL && Step != 0u) {
        (VOID)InterlockedExchange(
            &Adapter->QueueCreateFailureStep, (LONG)Step);
        (VOID)InterlockedExchange(
            &Adapter->QueueCreateFailureStatus, (LONG)Status);
    }
    return (int32_t)Status;
}

/*
 * Linux Asahi assigns one globally monotonic ID to each kernel Queue object
 * and carries it through QueueInfo::uuid, Notifier::generation, Start*
 * event_generation, and the work-item client sequence.  WDDM ContextId is a
 * small reusable table slot, so it is not a firmware identity.  Reusing it
 * let a later context inherit firmware state from hundreds of prior queue
 * lifetimes (the .245 TDR was logical queue 6, generation 481).
 *
 * DeviceLock serializes callers.  IDs 0 and 1 are reserved upstream; fail
 * closed on the practically unreachable 32-bit exhaustion rather than wrap
 * into a live or reserved firmware identity.
 */
static NTSTATUS AgxwQueueReserveFirmwareIdLocked(
    PAGXW_QUEUE_BACKEND_STATE State, uint32_t *FirmwareQueueId)
{
    if (State == NULL || FirmwareQueueId == NULL)
        return STATUS_INVALID_PARAMETER;
    if (agxw_queue_firmware_id_reserve(
            &State->NextFirmwareQueueId, FirmwareQueueId) !=
        AGXW_QUEUE_OK)
        return STATUS_INTEGER_OVERFLOW;
    return STATUS_SUCCESS;
}

static int32_t AgxwQueueCreate(
    void *Context, uint32_t ContextId,
    const struct agxw_context_description *Description,
    uint64_t *OutBackendCookie)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    PAGXW_DEVICE device;
    PAGXW_QUEUE_VM_HEAP_RUNTIME vm_runtime;
    PAGXW_QUEUE_CREATE_WORKSPACE workspace;
    struct agxw_uat_context vm_context;
    uint32_t index;
    uint32_t generation;
    uint32_t firmware_queue_id;
    ULONG failure_step = 0u;
    NTSTATUS status;

    if (adapter == NULL || Description == NULL || OutBackendCookie == NULL ||
        ContextId == 0u || ContextId > AGXW_MAX_CONTEXTS)
        return AgxwQueueCreateResult(
            adapter, 1u, STATUS_INVALID_PARAMETER);
    *OutBackendCookie = 0u;
    state = adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned ||
        InterlockedCompareExchange(&adapter->PagingPoisoned, 0, 0) != 0 ||
        adapter->Stopping || !adapter->Started || !adapter->HardwarePrepared ||
        !adapter->FirmwareBooted || adapter->HeapSetState == NULL ||
        adapter->Uat == NULL)
        return AgxwQueueCreateResult(
            adapter, 2u, STATUS_DEVICE_NOT_READY);
    if (state->Queues[ContextId - 1u] != NULL ||
        agxw_uat_backend_context_lookup(
            &adapter->UserUat, Description->vm_id, &vm_context) !=
            AGXW_UAT_BACKEND_OK ||
        vm_context.state != AGXW_UAT_CONTEXT_PUBLISHED)
        return AgxwQueueCreateResult(
            adapter, 3u, STATUS_INVALID_DEVICE_STATE);

    status = AgxwQueueEnsureEventsLocked(adapter);
    if (!NT_SUCCESS(status))
        return AgxwQueueCreateResult(adapter, 4u, status);
    status = AgxwQueueReserveFirmwareIdLocked(
        state, &firmware_queue_id);
    if (!NT_SUCCESS(status))
        return AgxwQueueCreateResult(adapter, 21u, status);
    workspace = (PAGXW_QUEUE_CREATE_WORKSPACE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*workspace), AGXW_QUEUE_WORKSPACE_TAG);
    if (workspace == NULL)
        return AgxwQueueCreateResult(
            adapter, 5u, STATUS_INSUFFICIENT_RESOURCES);
    RtlZeroMemory(workspace, sizeof(*workspace));
    runtime = (PAGXW_QUEUE_RUNTIME)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*runtime), AGXW_QUEUE_RUNTIME_TAG);
    if (runtime == NULL) {
        ExFreePoolWithTag(workspace, AGXW_QUEUE_WORKSPACE_TAG);
        return AgxwQueueCreateResult(
            adapter, 6u, STATUS_INSUFFICIENT_RESOURCES);
    }
    RtlZeroMemory(runtime, sizeof(*runtime));
    runtime->QueueId = ContextId;
    runtime->FirmwareQueueId = firmware_queue_id;
    runtime->VmId = Description->vm_id;
    ntasi_agx_buffer_slot_queue_init(&runtime->BufferSlot);
    ntasi_agx_queue_tpc_init(&runtime->Tpc);
    ntasi_agx_devctrl_destroy_transaction_init(
        &runtime->ContextDestroy);
    if (ntasi_agx_buffer_growth_init(
            &runtime->BufferGrowth,
            NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS) !=
        NTASI_AGX_BUFFER_GROWTH_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        failure_step = 7u;
        goto free_runtime;
    }
    /* Publish ownership before provisioning. A failed UAT rollback remains
     * reachable and blocks logical-id reuse instead of becoming an orphan. */
    state->Queues[ContextId - 1u] = runtime;
    agxw_queue_plan_build(
        workspace->Specs,
        adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION);
    agxw_queue_buffer_plan_build(
        &workspace->Specs[AGXW_QUEUE_OBJECT_COUNT]);
    status = AgxwQueueReserveLocked(
        adapter, workspace->Specs, AGXW_QUEUE_PERSISTENT_GLOBAL_COUNT,
        &runtime->Transaction);
    if (!NT_SUCCESS(status))
        failure_step = 8u;
    if (!NT_SUCCESS(status))
        goto fail;
    for (index = 0; index < AGXW_QUEUE_OBJECT_COUNT; index++) {
        status = AgxwQueueAllocationViewLocked(
            adapter, &runtime->Transaction.allocations[index],
            workspace->Specs[index].pipe, &workspace->Views[index]);
        if (!NT_SUCCESS(status))
            failure_step = 9u;
        if (!NT_SUCCESS(status))
            goto abort;
    }
    for (index = 0; index < AGXW_QUEUE_BUFFER_OBJECT_COUNT; index++) {
        status = AgxwQueueAllocationViewLocked(
            adapter,
            &runtime->Transaction.allocations[
                AGXW_QUEUE_OBJECT_COUNT + index],
            AGXW_QUEUE_NO_PIPE, &workspace->BufferViews[index]);
        if (!NT_SUCCESS(status))
            failure_step = 10u;
        if (!NT_SUCCESS(status))
            goto abort;
    }
    device = adapter->UserDevices[Description->vm_id];
    status = AgxwQueueVmHeapEnsureLocked(
        adapter, device, &vm_runtime, &failure_step);
    if (!NT_SUCCESS(status) && failure_step == 0u)
        failure_step = 11u;
    if (!NT_SUCCESS(status))
        goto abort;
    runtime->BufferVmRuntime = vm_runtime;
    agxw_queue_buffer_vm_plan_build(workspace->BufferVmSpecs);
    status = AgxwQueueBufferVmPrepareLocked(
        vm_runtime, workspace->BufferVmSpecs,
        &runtime->BufferVmTransaction);
    if (!NT_SUCCESS(status))
        failure_step = 12u;
    if (!NT_SUCCESS(status))
        goto abort;
    for (index = 0u; index < AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT; index++) {
        status = AgxwQueueBufferVmViewLocked(
            vm_runtime, &runtime->BufferVmTransaction.allocations[index],
            &workspace->BufferVmSpecs[index],
            &workspace->BufferVmViews[index]);
        if (!NT_SUCCESS(status))
            failure_step = 13u;
        if (!NT_SUCCESS(status))
            goto abort;
    }
    if (agxw_queue_materialize(
            firmware_queue_id, Description->priority, workspace->Views,
            adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION,
            &runtime->Materialized) != AGXW_QUEUE_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        failure_step = 14u;
        goto abort;
    }
    if (agxw_queue_buffer_materialize(
            workspace->BufferViews, workspace->BufferVmViews,
            adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION,
            &runtime->BufferMaterialized) != AGXW_QUEUE_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        failure_step = 15u;
        goto abort;
    }
    AgxwQueueFlushTransactionLocked(adapter, &runtime->Transaction);
    status = AgxwQueueVmHeapFlushTransactionLocked(
        vm_runtime, &runtime->BufferVmTransaction);
    if (!NT_SUCCESS(status)) {
        failure_step = 16u;
        goto abort;
    }
    if (ntasi_agx_vm_heap_transaction_publish(
            &vm_runtime->Set, &runtime->BufferVmTransaction) !=
        NTASI_AGX_VM_HEAP_OK) {
        AGXW_QUEUE_NOTE_POISON(vm_runtime, 27);
        status = STATUS_DEVICE_HARDWARE_ERROR;
        failure_step = 16u;
        goto abort;
    }
    runtime->BufferVmPublished = TRUE;
    if (ntasi_agx_heap_transaction_publish(
            adapter->HeapSetState, &runtime->Transaction) !=
        NTASI_AGX_HEAP_SET_OK) {
        status = STATUS_INVALID_DEVICE_STATE;
        failure_step = 17u;
        goto abort;
    }
    runtime->Published = TRUE;
    /* A recycled logical ContextId must never inherit a terminal proof from
     * the prior queue generation, even if provisioning later rolls back. */
    RtlZeroMemory(
        adapter->BarrierTerminalReceipts[ContextId - 1u],
        sizeof(adapter->BarrierTerminalReceipts[ContextId - 1u]));
    if (ntasi_agx_queue_create(
            &state->SubmissionStore, ContextId,
            NTASI_AGX_G14X_WQ_ENTRY_COUNT, &generation) !=
        NTASI_AGX_QUEUE_OK) {
        status = STATUS_OBJECT_NAME_COLLISION;
        failure_step = 18u;
        goto abort;
    }
    runtime->QueueGeneration = generation;
    runtime->LedgerCreated = TRUE;
    *OutBackendCookie = generation;
    RtlZeroMemory(workspace, sizeof(*workspace));
    ExFreePoolWithTag(workspace, AGXW_QUEUE_WORKSPACE_TAG);
    return 0;

abort:
    {
        NTSTATUS cleanup = AgxwQueueRuntimeAbortLocked(adapter, runtime);

        if (!NT_SUCCESS(cleanup)) {
            AGXW_QUEUE_NOTE_POISON(state, 28);
            RtlZeroMemory(workspace, sizeof(*workspace));
            ExFreePoolWithTag(workspace, AGXW_QUEUE_WORKSPACE_TAG);
            return AgxwQueueCreateResult(adapter, 19u, cleanup);
        }
        runtime->Published = FALSE;
    }
fail:
    if (runtime->Transaction.state == NTASI_AGX_HEAP_TX_OPEN ||
        runtime->BufferVmTransaction.state ==
            NTASI_AGX_VM_HEAP_TX_OPEN ||
        runtime->BufferVmTransaction.state ==
            NTASI_AGX_VM_HEAP_TX_PUBLISHED) {
        AGXW_QUEUE_NOTE_POISON(state, 29);
        RtlZeroMemory(workspace, sizeof(*workspace));
        ExFreePoolWithTag(workspace, AGXW_QUEUE_WORKSPACE_TAG);
        return AgxwQueueCreateResult(
            adapter, failure_step != 0u ? failure_step : 20u, status);
    }
    state->Queues[ContextId - 1u] = NULL;
    RtlZeroMemory(runtime, sizeof(*runtime));
    ExFreePoolWithTag(runtime, AGXW_QUEUE_RUNTIME_TAG);
    RtlZeroMemory(workspace, sizeof(*workspace));
    ExFreePoolWithTag(workspace, AGXW_QUEUE_WORKSPACE_TAG);
    return AgxwQueueCreateResult(
        adapter, failure_step != 0u ? failure_step : 20u, status);

free_runtime:
    RtlZeroMemory(runtime, sizeof(*runtime));
    ExFreePoolWithTag(runtime, AGXW_QUEUE_RUNTIME_TAG);
    RtlZeroMemory(workspace, sizeof(*workspace));
    ExFreePoolWithTag(workspace, AGXW_QUEUE_WORKSPACE_TAG);
    return AgxwQueueCreateResult(
        adapter, failure_step != 0u ? failure_step : 20u, status);
}

/* DeviceLock is held. The firmware stage already validated and froze the
 * source-generated DevCtrl layout entry, so teardown needs only this compact
 * live view and never re-materializes the full channel graph on the stack. */
static NTSTATUS AgxwQueueDeviceControlLiveLocked(
    PAGXW_ADAPTER Adapter, struct ntasi_agx_devctrl_live *Live,
    PAGXW_INITDATA_ALLOCATION *PrivateRecord)
{
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    PAGXW_INITDATA_ALLOCATION private_record;
    PAGXW_INITDATA_ALLOCATION shared_record;

    if (Adapter == NULL || Live == NULL || PrivateRecord == NULL ||
        !Adapter->DeviceControlChannelReady)
        return STATUS_INVALID_DEVICE_STATE;
    channel = &Adapter->DeviceControlChannel;
    private_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    shared_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    if (!private_record->PrimaryMapped ||
        private_record->Backing.CpuAddress == NULL ||
        private_record->Backing.Mdl == NULL ||
        private_record->Backing.CacheType != MmCached ||
        !shared_record->PrimaryMapped ||
        shared_record->Backing.CpuAddress == NULL ||
        shared_record->Backing.Mdl == NULL ||
        shared_record->Backing.CacheType == MmCached ||
        channel->ring_access != NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ||
        channel->message_size == 0u || channel->message_count < 2u ||
        channel->subchannels != 1u ||
        channel->message_count >
            channel->ring_size / (size_t)channel->message_size ||
        channel->ring_offset > private_record->Backing.Size ||
        channel->ring_size >
            private_record->Backing.Size - channel->ring_offset ||
        channel->state_offset > shared_record->Backing.Size ||
        channel->state_size >
            shared_record->Backing.Size - channel->state_offset ||
        channel->state_size <
            NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlZeroMemory(Live, sizeof(*Live));
    Live->ring = (uint8_t *)private_record->Backing.CpuAddress +
                 channel->ring_offset;
    Live->ring_size = channel->ring_size;
    Live->state = (uint8_t *)shared_record->Backing.CpuAddress +
                  channel->state_offset;
    Live->state_size = channel->state_size;
    Live->message_count = channel->message_count;
    Live->message_size = channel->message_size;
    *PrivateRecord = private_record;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueRtkitSendStatus(int Result)
{
    switch (Result) {
    case NTASI_AGX_RTKIT_TRANSPORT_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_RTKIT_TRANSPORT_ERR_ALLOCATE:
    case NTASI_AGX_RTKIT_TRANSPORT_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_RTKIT_TRANSPORT_ERR_STATE:
        return STATUS_DEVICE_NOT_READY;
    default:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
}

static BOOLEAN AgxwQueueContextDestroyInFlightLocked(
    _In_opt_ const AGXW_QUEUE_RUNTIME *Runtime)
{
    if (Runtime == NULL)
        return FALSE;
    return Runtime->ContextGarbageSnapshotted ||
        (!Runtime->DestroyAcknowledged &&
         Runtime->ContextDestroy.state != NTASI_AGX_DEVCTRL_DESTROY_IDLE);
}

static VOID AgxwQueueResetUnpublishedContextDestroyLocked(
    _Inout_ PAGXW_QUEUE_RUNTIME Runtime)
{
    if (Runtime == NULL ||
        Runtime->ContextDestroy.state == NTASI_AGX_DEVCTRL_DESTROY_PUBLISHED ||
        Runtime->ContextDestroy.state == NTASI_AGX_DEVCTRL_DESTROY_SENT ||
        Runtime->ContextDestroy.state == NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED)
        return;
    ntasi_agx_devctrl_destroy_transaction_init(&Runtime->ContextDestroy);
    RtlZeroMemory(&Runtime->ContextGarbage, sizeof(Runtime->ContextGarbage));
    Runtime->ContextGarbageSnapshotted = FALSE;
}

static VOID AgxwQueueResetUnpublishedHeapFlushLocked(
    _Inout_ PAGXW_QUEUE_BACKEND_STATE State)
{
    if (State == NULL ||
        State->HeapFlushTransaction.state ==
            NTASI_AGX_DEVCTRL_DESTROY_PUBLISHED ||
        State->HeapFlushTransaction.state == NTASI_AGX_DEVCTRL_DESTROY_SENT ||
        State->HeapFlushTransaction.state ==
            NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED)
        return;
    ntasi_agx_devctrl_destroy_transaction_init(&State->HeapFlushTransaction);
    RtlZeroMemory(&State->HeapFlushGarbage, sizeof(State->HeapFlushGarbage));
    State->HeapFlushGarbageSnapshotted = FALSE;
}

/*
 * Reap any orphaned or already-acknowledged sibling context-destroy
 * transaction before serializing a new DestroyContext or HeapFlush.
 *
 * dxgkrnl never retries a timed-out DestroyContext. Without reaping here, one
 * abandoned SENT/PUBLISHED/pre-publish transaction (or an ACKNOWLEDGED context
 * that later hit a transient stage-7 busy) would leave ContextDestroy.state !=
 * IDLE permanently, failing every subsequent DestroyContext at stage 51 and
 * every firmware heap GC flush with STATUS_DEVICE_BUSY.
 */
static NTSTATUS AgxwQueueReapPendingContextDestroyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ PAGXW_QUEUE_RUNTIME ExcludeRuntime)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    struct ntasi_agx_devctrl_live live;
    PAGXW_INITDATA_ALLOCATION private_record = NULL;
    BOOLEAN live_ready = FALSE;
    uint32_t index;

    if (Adapter == NULL || Adapter->QueueBackendState == NULL ||
        Adapter->HeapSetState == NULL)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    RtlZeroMemory(&live, sizeof(live));

    for (index = 0u; index < AGXW_MAX_CONTEXTS; index++) {
        PAGXW_QUEUE_RUNTIME other = state->Queues[index];

        if (other == NULL || other == ExcludeRuntime ||
            !AgxwQueueContextDestroyInFlightLocked(other))
            continue;
        if (other->ContextDestroy.state == NTASI_AGX_DEVCTRL_DESTROY_IDLE ||
            other->ContextDestroy.state == NTASI_AGX_DEVCTRL_DESTROY_PREPARED ||
            other->ContextDestroy.state == NTASI_AGX_DEVCTRL_DESTROY_WRITTEN) {
            AgxwQueueResetUnpublishedContextDestroyLocked(other);
            continue;
        }
        if (other->ContextDestroy.state ==
            NTASI_AGX_DEVCTRL_DESTROY_PUBLISHED) {
            int send_res = ntasi_agx_rtkit_transport_send(
                &Adapter->RtkitTransportState, NTASI_AGX_EP_DOORBELL,
                ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL));

            if (!NT_SUCCESS(AgxwQueueRtkitSendStatus(send_res)) ||
                ntasi_agx_devctrl_destroy_mark_sent(
                    &other->ContextDestroy) != NTASI_AGX_OK)
                return STATUS_DEVICE_BUSY;
        }
        if (other->ContextDestroy.state == NTASI_AGX_DEVCTRL_DESTROY_SENT) {
            bool acknowledged = false;
            int obs_res;

            if (!live_ready) {
                NTSTATUS live_status = AgxwQueueDeviceControlLiveLocked(
                    Adapter, &live, &private_record);

                if (!NT_SUCCESS(live_status))
                    return STATUS_DEVICE_BUSY;
                live_ready = TRUE;
            }
            KeMemoryBarrier();
            obs_res = ntasi_agx_devctrl_destroy_observe(
                &live, &other->ContextDestroy, &acknowledged);
            if (obs_res != NTASI_AGX_OK || !acknowledged) {
                if (obs_res == NTASI_AGX_OK && !acknowledged) {
                    /* Re-ring DEVCTRL so a sibling sent right before or during
                     * a firmware halt/resume cycle cannot stay unacknowledged
                     * forever and starve later context destroys at stage 51. */
                    (VOID)ntasi_agx_rtkit_transport_send(
                        &Adapter->RtkitTransportState, NTASI_AGX_EP_DOORBELL,
                        ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL));
                }
                return STATUS_DEVICE_BUSY;
            }
        }
        if (other->ContextDestroy.state !=
            NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED)
            return STATUS_DEVICE_BUSY;
        if (other->ContextGarbageSnapshotted) {
            if (ntasi_agx_heap_garbage_collect(
                    Adapter->HeapSetState, &other->ContextGarbage) !=
                NTASI_AGX_HEAP_SET_OK)
                return STATUS_DEVICE_HARDWARE_ERROR;
            RtlZeroMemory(&other->ContextGarbage,
                          sizeof(other->ContextGarbage));
            other->ContextGarbageSnapshotted = FALSE;
        }
        other->DestroyAcknowledged = TRUE;
    }
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwQueueHeapFlushPendingLocked(
    _In_ const AGXW_QUEUE_BACKEND_STATE *State)
{
    return State != NULL &&
        (State->HeapFlushTransaction.state !=
             NTASI_AGX_DEVCTRL_DESTROY_IDLE ||
         State->HeapFlushGarbageSnapshotted);
}

/*
 * Linux Asahi and AppleAgxGpu flush the firmware object cache with the one
 * non-context DestroyContext encoding (ff/ff/null) before collecting retired
 * private/GPU-RO heap nodes. Keep the command and its pre-publication garbage
 * snapshot in adapter lifetime state so timeout retry observes the original
 * rptr target and never enqueues a duplicate or collects newer retirement.
 * DeviceLock is the WDDM DeviceControl single-producer lock.
 */
static NTSTATUS AgxwQueueHeapFlushFirmwareCacheLockedInner(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Out_opt_ uint64_t *Polls,
    _Out_opt_ uint64_t *Objects,
    _Out_opt_ uint64_t *Bytes)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    struct ntasi_agx_destroy_context context;
    struct ntasi_agx_devctrl_live live;
    PAGXW_INITDATA_ALLOCATION private_record;
    uint32_t index;
    int result;
    NTSTATUS status;

    if (Polls != NULL)
        *Polls = 0u;
    if (Objects != NULL)
        *Objects = 0u;
    if (Bytes != NULL)
        *Bytes = 0u;
    if (Adapter == NULL || Adapter->QueueBackendState == NULL ||
        Adapter->HeapSetState == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (!Adapter->FirmwareBooted || !Adapter->InitdataGraphReady ||
        !Adapter->InitdataPublished || !Adapter->RtkitInitialized ||
        !Adapter->AscCpuStarted || !Adapter->PowerDomainsAcquired)
        return STATUS_DEVICE_NOT_READY;
    state = Adapter->QueueBackendState;
    if (state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;

    /* A queue-destroy snapshot and a device-global flush snapshot may never
     * overlap: either command would otherwise collect the other's prefix.
     * Reap any completed or unpublished sibling destroy first so a previously
     * timed-out DestroyContext cannot deadlock heap GC permanently. */
    status = AgxwQueueReapPendingContextDestroyLocked(Adapter, NULL);
    if (!NT_SUCCESS(status))
        return status;

    if (state->HeapFlushTransaction.state ==
            NTASI_AGX_DEVCTRL_DESTROY_IDLE &&
        !state->HeapFlushGarbageSnapshotted) {
        result = ntasi_agx_heap_garbage_snapshot(
            Adapter->HeapSetState, &state->HeapFlushGarbage);
        if (result != NTASI_AGX_HEAP_SET_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        state->HeapFlushGarbageSnapshotted = TRUE;
        if (Objects != NULL) {
            *Objects =
                (uint64_t)state->HeapFlushGarbage.private_count +
                state->HeapFlushGarbage.gpu_ro_count;
        }
        if (Bytes != NULL) {
            *Bytes =
                state->HeapFlushGarbage.private_bytes +
                state->HeapFlushGarbage.gpu_ro_bytes;
        }
    }
    if (!state->HeapFlushGarbageSnapshotted)
        return STATUS_INVALID_DEVICE_STATE;

    status = AgxwQueueDeviceControlLiveLocked(
        Adapter, &live, &private_record);
    if (!NT_SUCCESS(status)) {
        AgxwQueueResetUnpublishedHeapFlushLocked(state);
        return status;
    }
    if (state->HeapFlushTransaction.state ==
        NTASI_AGX_DEVCTRL_DESTROY_IDLE) {
        ntasi_agx_destroy_context_cache_flush_init(&context);
        result = ntasi_agx_devctrl_destroy_prepare(
            &ntasi_agx_ver_g14x, &context, &live,
            &state->HeapFlushTransaction);
        if (result != NTASI_AGX_OK) {
            AgxwQueueResetUnpublishedHeapFlushLocked(state);
            return result == NTASI_AGX_ERR_RANGE ?
                STATUS_DEVICE_BUSY : STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (state->HeapFlushTransaction.state ==
        NTASI_AGX_DEVCTRL_DESTROY_PREPARED) {
        result = ntasi_agx_devctrl_destroy_write(
            &live, &state->HeapFlushTransaction);
        if (result != NTASI_AGX_OK) {
            AgxwQueueResetUnpublishedHeapFlushLocked(state);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (state->HeapFlushTransaction.state ==
        NTASI_AGX_DEVCTRL_DESTROY_WRITTEN) {
        KeFlushIoBuffers(private_record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        result = ntasi_agx_devctrl_destroy_publish(
            &live, &state->HeapFlushTransaction);
        if (result != NTASI_AGX_OK) {
            AgxwQueueResetUnpublishedHeapFlushLocked(state);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        KeMemoryBarrier();
    }
    if (state->HeapFlushTransaction.state ==
        NTASI_AGX_DEVCTRL_DESTROY_PUBLISHED) {
        result = ntasi_agx_rtkit_transport_send(
            &Adapter->RtkitTransportState, NTASI_AGX_EP_DOORBELL,
            ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL));
        status = AgxwQueueRtkitSendStatus(result);
        if (!NT_SUCCESS(status))
            return status;
        result = ntasi_agx_devctrl_destroy_mark_sent(
            &state->HeapFlushTransaction);
        if (result != NTASI_AGX_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (state->HeapFlushTransaction.state !=
        NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED) {
        if (state->HeapFlushTransaction.state !=
            NTASI_AGX_DEVCTRL_DESTROY_SENT)
            return STATUS_INVALID_DEVICE_STATE;
        for (index = 0u;
             index < AGXW_QUEUE_CONTEXT_DESTROY_POLL_LIMIT; index++) {
            bool acknowledged = false;

            if (Polls != NULL)
                (*Polls)++;
            KeMemoryBarrier();
            result = ntasi_agx_devctrl_destroy_observe(
                &live, &state->HeapFlushTransaction, &acknowledged);
            if (result != NTASI_AGX_OK)
                return STATUS_DEVICE_PROTOCOL_ERROR;
            if (acknowledged)
                break;
            KeStallExecutionProcessor(
                AGXW_QUEUE_CONTEXT_DESTROY_STALL_USEC);
        }
        if (state->HeapFlushTransaction.state !=
            NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED)
            return STATUS_IO_TIMEOUT;
    }

    result = ntasi_agx_heap_garbage_collect(
        Adapter->HeapSetState, &state->HeapFlushGarbage);
    if (result != NTASI_AGX_HEAP_SET_OK)
        return STATUS_DEVICE_HARDWARE_ERROR;
    ntasi_agx_devctrl_destroy_transaction_init(
        &state->HeapFlushTransaction);
    RtlZeroMemory(
        &state->HeapFlushGarbage, sizeof(state->HeapFlushGarbage));
    state->HeapFlushGarbageSnapshotted = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueHeapFlushFirmwareCacheLocked(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    LARGE_INTEGER start;
    LARGE_INTEGER end;
    uint64_t polls = 0u;
    uint64_t objects = 0u;
    uint64_t bytes = 0u;
    BOOLEAN measure = AgxwDiagnosticsCountersEnabled(Adapter);
    NTSTATUS status;

    start.QuadPart = measure ?
        KeQueryPerformanceCounter(NULL).QuadPart : -1;
    status = AgxwQueueHeapFlushFirmwareCacheLockedInner(
        Adapter, measure ? &polls : NULL,
        measure ? &objects : NULL, measure ? &bytes : NULL);

    if (!measure)
        return status;
    end = KeQueryPerformanceCounter(NULL);
    AgxwPerfRecordQpcInterval(
        &Adapter->HeapFirmwareFlushCalls,
        &Adapter->HeapFirmwareFlushTicks, start, end);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->HeapFirmwareFlushPolls, (LONG64)polls);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->HeapFirmwareFlushObjects, (LONG64)objects);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->HeapFirmwareFlushBytes, (LONG64)bytes);
    if (NT_SUCCESS(status))
        (VOID)InterlockedIncrement64(
            &Adapter->HeapFirmwareFlushCompletions);
    return status;
}

static NTSTATUS AgxwQueueHeapEnsureRequiredCapacityLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_reads_(NTASI_AGX_HEAP_CLASS_COUNT) const uint32_t *Required)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    bool flush_required = false;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || Adapter->QueueBackendState == NULL ||
        Adapter->HeapSetState == NULL || Required == NULL)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (AgxwQueueHeapFlushPendingLocked(state)) {
        status = AgxwQueueHeapFlushFirmwareCacheLocked(Adapter);
        if (!NT_SUCCESS(status))
            return status;
    }
    result = ntasi_agx_heap_garbage_flush_required(
        Adapter->HeapSetState, Required, &flush_required);
    if (result != NTASI_AGX_HEAP_SET_OK)
        return STATUS_DEVICE_HARDWARE_ERROR;
    if (!flush_required)
        return STATUS_SUCCESS;
    return AgxwQueueHeapFlushFirmwareCacheLocked(Adapter);
}

static NTSTATUS AgxwQueueHeapFlushFirmwareCacheLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
static NTSTATUS AgxwQueueHeapEnsureNodeCapacityForSpecsLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_reads_(Count) const struct agxw_queue_object_spec *Specs,
    uint32_t Count)
{
    uint32_t required[NTASI_AGX_HEAP_CLASS_COUNT];

    if (agxw_queue_heap_node_requirements(
            Specs, Count, required) != AGXW_QUEUE_OK)
        return STATUS_INVALID_PARAMETER;
    return AgxwQueueHeapEnsureRequiredCapacityLocked(Adapter, required);
}

static NTSTATUS AgxwQueueHeapEnsureNodeCapacityLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory)
{
    uint32_t required[NTASI_AGX_HEAP_CLASS_COUNT];
    uint32_t index;

    if (Adapter == NULL || Adapter->QueueBackendState == NULL ||
        Adapter->HeapSetState == NULL || Memory == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(required, sizeof(required));
    for (index = 0u; index < Memory->global_count; index++) {
        uint8_t heap_class = Memory->global[index].heap_class;

        if (heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            required[heap_class] == UINT32_MAX)
            return STATUS_INVALID_PARAMETER;
        required[heap_class]++;
    }
    return AgxwQueueHeapEnsureRequiredCapacityLocked(Adapter, required);
}

/* DeviceLock + PASSIVE_LEVEL. This is the exact shared-core transaction used
 * by AppleAgxGpu: snapshot live firmware-mutated GpuContextData, reserve and
 * publish one fw13.5 compact DestroyContext, ring DevCtrl once, then retain
 * backing until the channel rptr acknowledges that exact after_wptr. */
static NTSTATUS AgxwQueueDestroyFirmwareContextLocked(
    PAGXW_ADAPTER Adapter, PAGXW_QUEUE_RUNTIME Runtime,
    uint32_t *FailureStage)
{
    struct ntasi_agx_destroy_context context;
    struct ntasi_agx_devctrl_live live;
    PAGXW_INITDATA_ALLOCATION private_record;
    const struct ntasi_agx_heap_transaction_allocation *allocation = NULL;
    struct agxw_queue_object_view view;
    PAGXW_QUEUE_HEAP_BLOCK block;
    NTSTATUS status;
    uint32_t index;
    int result;

    if (FailureStage == NULL)
        return STATUS_INVALID_PARAMETER;
    *FailureStage = 51u;
    if (Adapter == NULL || Runtime == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->FirmwareObserved || Runtime->DestroyAcknowledged)
        return STATUS_SUCCESS;

    /* 0.1.428: TEARDOWN MUST ALWAYS BE ABLE TO MAKE PROGRESS.
     *
     * Check firmware-down and IRQL before checking sibling DevCtrl state so a
     * dead firmware never traps teardown at stage 51 behind an abandoned
     * sibling transaction. */
    if (!Adapter->FirmwareBooted || !Adapter->InitdataGraphReady ||
        !Adapter->InitdataPublished || !Adapter->RtkitInitialized ||
        !Adapter->AscCpuStarted || !Adapter->PowerDomainsAcquired)
        return STATUS_SUCCESS;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_RETRY;

    /* DeviceLock used to cover a 200 ms busy-poll below.  A firmware TIMEOUT
     * halts AGX before publishing its Event message, and the completion path
     * that clears halted and sets resume needs this same lock.  Context
     * teardown could therefore wait for a DevCtrl rptr that halted firmware
     * could not advance while excluding the only code that could resume it.
     *
     * The retained transaction already makes observation retry-safe.  Keep
     * exactly one context-destroy transaction outstanding so dropping the
     * lock between observations cannot overlap allocator garbage snapshots.
     * Reap any completed or unpublished sibling transaction first so an
     * abandoned DestroyContext can never wedge stage 51 permanently. */
    status = AgxwQueueReapPendingContextDestroyLocked(Adapter, Runtime);
    if (!NT_SUCCESS(status))
        return status;

    *FailureStage = 52u;
    status = AgxwQueueDeviceControlLiveLocked(
        Adapter, &live, &private_record);
    if (!NT_SUCCESS(status)) {
        AgxwQueueResetUnpublishedContextDestroyLocked(Runtime);
        return status;
    }

    if (Runtime->ContextDestroy.state ==
        NTASI_AGX_DEVCTRL_DESTROY_IDLE) {
        if (!Runtime->ContextGarbageSnapshotted) {
            *FailureStage = 53u;
            result = ntasi_agx_heap_garbage_snapshot(
                Adapter->HeapSetState, &Runtime->ContextGarbage);
            if (result != NTASI_AGX_HEAP_SET_OK)
                return STATUS_DEVICE_HARDWARE_ERROR;
            Runtime->ContextGarbageSnapshotted = TRUE;
        }
        *FailureStage = 54u;
        for (index = 0u;
             index < Runtime->Transaction.allocation_count; index++) {
            const struct ntasi_agx_heap_transaction_allocation *candidate =
                &Runtime->Transaction.allocations[index];

            if (candidate->role != AGXW_QUEUE_ROLE_GPU_CONTEXT)
                continue;
            if (allocation != NULL) {
                AgxwQueueResetUnpublishedContextDestroyLocked(Runtime);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            allocation = candidate;
        }
        if (allocation == NULL ||
            allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS) {
            AgxwQueueResetUnpublishedContextDestroyLocked(Runtime);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        *FailureStage = 55u;
        status = AgxwQueueAllocationViewLocked(
            Adapter, allocation, AGXW_QUEUE_NO_PIPE, &view);
        if (!NT_SUCCESS(status) || view.cpu == NULL || view.dva == 0u ||
            view.role != AGXW_QUEUE_ROLE_GPU_CONTEXT ||
            view.size < NTASI_AGX_G14X_GPU_CONTEXT_SIZE) {
            AgxwQueueResetUnpublishedContextDestroyLocked(Runtime);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        *FailureStage = 56u;
        block = &Adapter->QueueBackendState->Blocks[
            allocation->heap_class][allocation->allocation.block];
        if (block->Backing.Mdl == NULL) {
            AgxwQueueResetUnpublishedContextDestroyLocked(Runtime);
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (block->Backing.CacheType == MmCached)
            KeFlushIoBuffers(block->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        RtlZeroMemory(&context, sizeof(context));
        context.gpu_context_dva = view.dva;
        context.ctx_0 = *(volatile uint8_t *)(view.cpu + 0x00u);
        context.ctx_1 = *(volatile uint8_t *)(view.cpu + 0x01u);
        context.ctx_4 = *(volatile uint8_t *)(view.cpu + 0x04u);
        context.ctx_23 = *(volatile uint8_t *)(view.cpu + 0x23u);
        *FailureStage = 57u;
        result = ntasi_agx_devctrl_destroy_prepare(
            &ntasi_agx_ver_g14x, &context, &live,
            &Runtime->ContextDestroy);
        if (result != NTASI_AGX_OK) {
            AgxwQueueResetUnpublishedContextDestroyLocked(Runtime);
            return result == NTASI_AGX_ERR_RANGE ?
                STATUS_DEVICE_BUSY : STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (Runtime->ContextDestroy.state ==
        NTASI_AGX_DEVCTRL_DESTROY_PREPARED) {
        *FailureStage = 58u;
        result = ntasi_agx_devctrl_destroy_write(
            &live, &Runtime->ContextDestroy);
        if (result != NTASI_AGX_OK) {
            AgxwQueueResetUnpublishedContextDestroyLocked(Runtime);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (Runtime->ContextDestroy.state ==
        NTASI_AGX_DEVCTRL_DESTROY_WRITTEN) {
        *FailureStage = 59u;
        KeFlushIoBuffers(private_record->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        result = ntasi_agx_devctrl_destroy_publish(
            &live, &Runtime->ContextDestroy);
        if (result != NTASI_AGX_OK) {
            AgxwQueueResetUnpublishedContextDestroyLocked(Runtime);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        KeMemoryBarrier();
    }
    if (Runtime->ContextDestroy.state ==
        NTASI_AGX_DEVCTRL_DESTROY_PUBLISHED) {
        *FailureStage = 60u;
        result = ntasi_agx_rtkit_transport_send(
            &Adapter->RtkitTransportState, NTASI_AGX_EP_DOORBELL,
            ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL));
        status = AgxwQueueRtkitSendStatus(result);
        if (!NT_SUCCESS(status))
            return status;
        *FailureStage = 61u;
        result = ntasi_agx_devctrl_destroy_mark_sent(
            &Runtime->ContextDestroy);
        if (result != NTASI_AGX_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Runtime->ContextDestroy.state ==
        NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED)
        goto collect;
    *FailureStage = 62u;
    if (Runtime->ContextDestroy.state !=
        NTASI_AGX_DEVCTRL_DESTROY_SENT)
        return STATUS_INVALID_DEVICE_STATE;

    {
        bool acknowledged;

        *FailureStage = 63u;
        KeMemoryBarrier();
        result = ntasi_agx_devctrl_destroy_observe(
            &live, &Runtime->ContextDestroy, &acknowledged);
        if (result != NTASI_AGX_OK)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        if (acknowledged)
            goto collect;
    }
    *FailureStage = 64u;
    return STATUS_RETRY;

collect:
    *FailureStage = 65u;
    if (!Runtime->ContextGarbageSnapshotted)
        return STATUS_INVALID_DEVICE_STATE;
    *FailureStage = 66u;
    result = ntasi_agx_heap_garbage_collect(
        Adapter->HeapSetState, &Runtime->ContextGarbage);
    if (result != NTASI_AGX_HEAP_SET_OK)
        return STATUS_DEVICE_HARDWARE_ERROR;
    RtlZeroMemory(&Runtime->ContextGarbage,
                  sizeof(Runtime->ContextGarbage));
    Runtime->ContextGarbageSnapshotted = FALSE;
    Runtime->DestroyAcknowledged = TRUE;
    *FailureStage = 100u;
    return STATUS_SUCCESS;
}

static int32_t AgxwQueueDestroyResult(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t Stage,
    int32_t Status)
{
    if (Adapter == NULL)
        return Status;
    if (Status == 0) {
        (VOID)InterlockedIncrement(&Adapter->QueueDestroySuccessCount);
    } else {
        (VOID)InterlockedIncrement(&Adapter->QueueDestroyFailureCount);
        (VOID)InterlockedExchange(
            &Adapter->QueueDestroyLastContextId, (LONG)ContextId);
        (VOID)InterlockedExchange(
            &Adapter->QueueDestroyLastStage, (LONG)Stage);
        (VOID)InterlockedExchange(
            &Adapter->QueueDestroyLastStatus, (LONG)Status);
    }
    return Status;
}

static int32_t AgxwQueueDestroy(
    void *Context, uint32_t ContextId, uint64_t BackendCookie,
    const struct agxw_context_description *Description)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    BOOLEAN tdr_dma_quiesced;
    int slot_result;
    int result;

    if (adapter != NULL)
        (VOID)InterlockedIncrement(&adapter->QueueDestroyEntryCount);
    if (adapter == NULL || Description == NULL || ContextId == 0u ||
        ContextId > AGXW_MAX_CONTEXTS || BackendCookie == 0u)
        return AgxwQueueDestroyResult(
            adapter, ContextId, 1u, (int32_t)STATUS_INVALID_PARAMETER);
    state = adapter->QueueBackendState;
    if (state == NULL)
        return AgxwQueueDestroyResult(
            adapter, ContextId, 2u, (int32_t)STATUS_DEVICE_NOT_READY);
    runtime = state->Queues[ContextId - 1u];
    if (runtime == NULL || runtime->QueueId != ContextId ||
        runtime->VmId != Description->vm_id ||
        (uint64_t)runtime->QueueGeneration != BackendCookie ||
        !runtime->Published || !runtime->LedgerCreated)
        return AgxwQueueDestroyResult(
            adapter, ContextId, 2u, (int32_t)STATUS_INVALID_HANDLE);
    result = ntasi_agx_queue_can_destroy(
        &state->SubmissionStore, ContextId);
    if (result == NTASI_AGX_QUEUE_ERR_BUSY) {
        uint32_t live_records = 0u;
        uint32_t prepared_record = 0u;
        uint32_t pending_commands = 0u;
        uint32_t pending_events = 0u;

        (void)ntasi_agx_queue_destroy_blockers(
            &state->SubmissionStore, ContextId, &live_records,
            &prepared_record, &pending_commands, &pending_events);
        (VOID)InterlockedExchange(
            &adapter->QueueDestroyLiveRecords, (LONG)live_records);
        (VOID)InterlockedExchange(
            &adapter->QueueDestroyPreparedRecord, (LONG)prepared_record);
        (VOID)InterlockedExchange(
            &adapter->QueueDestroyPendingCommands, (LONG)pending_commands);
        (VOID)InterlockedExchange(
            &adapter->QueueDestroyPendingEvents, (LONG)pending_events);
        return AgxwQueueDestroyResult(
            adapter, ContextId, 3u, (int32_t)STATUS_DEVICE_BUSY);
    }
    if (result != NTASI_AGX_QUEUE_OK)
        return AgxwQueueDestroyResult(
            adapter, ContextId, 4u,
            (int32_t)STATUS_INVALID_DEVICE_STATE);

    tdr_dma_quiesced = state->Poisoned &&
        InterlockedCompareExchange(
            &adapter->TdrDmaQuiesced, 0, 0) != 0 &&
        InterlockedCompareExchange(
            &adapter->MailboxQuiescing, 0, 0) != 0 &&
        !adapter->FirmwareBooted && !adapter->AscCpuStarted;
    /* 0.1.430: "the firmware cannot participate in this teardown" is one fact
     * and must gate BOTH halves of it.  0.1.428 skipped the firmware destroy
     * when the firmware was down but left the acknowledgement gate below
     * intact, so DestroyAcknowledged could never become true and stage 6
     * refused with STATUS_DEVICE_BUSY forever -- which IS retryable, so
     * AgxwDestroyContext spun: measured QUEUE_DESTROY entry=752 success=2
     * failure=750, all stage 6.  A firmware that is not running can neither
     * observe the graph nor produce the ACK, which is precisely the deadlock
     * the tdr_dma_quiesced escape already exists to avoid. */
    const BOOLEAN firmware_gone =
        !adapter->FirmwareBooted || !adapter->InitdataGraphReady ||
        !adapter->InitdataPublished || !adapter->RtkitInitialized ||
        !adapter->AscCpuStarted || !adapter->PowerDomainsAcquired;
    if (runtime->FirmwareObserved && !tdr_dma_quiesced && !firmware_gone) {
        uint32_t destroy_stage = 50u;
        NTSTATUS destroy_status;

        if (AgxwQueueHeapFlushPendingLocked(state)) {
            destroy_stage = 49u;
            destroy_status = AgxwQueueHeapFlushFirmwareCacheLocked(adapter);
            if (!NT_SUCCESS(destroy_status))
                return AgxwQueueDestroyResult(
                    adapter, ContextId, destroy_stage,
                    (int32_t)destroy_status);
        }
        destroy_status = AgxwQueueDestroyFirmwareContextLocked(
            adapter, runtime, &destroy_stage);

        if (!NT_SUCCESS(destroy_status))
            return AgxwQueueDestroyResult(
                adapter, ContextId, destroy_stage,
                (int32_t)destroy_status);
    }
    /* SubmitCommandVirtual will mark this boundary only after an accepted
     * RunWorkQueue doorbell. Once crossed, the live GpuContextData/QueueInfo
     * graph remains published until the retained DevCtrl transaction reaches
     * ACKNOWLEDGED. The sole exception is a terminal TDR stop after the
     * reset path durably proved ASC CPU_CONTROL.START clear and abandoned every
     * transient queue owner; firmware can no longer observe this graph or
     * produce the ACK, so retaining it would deadlock StopDevice forever. */
    if (runtime->FirmwareObserved &&
        (!runtime->DestroyAcknowledged ||
         runtime->ContextDestroy.state !=
             NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED) &&
        !tdr_dma_quiesced && !firmware_gone)
        return AgxwQueueDestroyResult(
            adapter, ContextId, 6u, (int32_t)STATUS_DEVICE_BUSY);
    slot_result = ntasi_agx_buffer_slot_queue_shutdown(
        &runtime->BufferSlot);
    if (slot_result == NTASI_AGX_BUFFER_SLOT_ERR_BUSY)
        return AgxwQueueDestroyResult(
            adapter, ContextId, 7u, (int32_t)STATUS_DEVICE_BUSY);
    if (slot_result != NTASI_AGX_BUFFER_SLOT_OK) {
        AGXW_QUEUE_NOTE_POISON(state, 30);
        return AgxwQueueDestroyResult(
            adapter, ContextId, 7u,
            (int32_t)STATUS_DEVICE_HARDWARE_ERROR);
    }
    {
        NTSTATUS tpc_status = AgxwQueueTpcShutdownCollectLocked(runtime);

        if (!NT_SUCCESS(tpc_status))
            return AgxwQueueDestroyResult(
                adapter, ContextId, 8u, (int32_t)tpc_status);
    }
    if (!NT_SUCCESS(AgxwQueueGrowthRetireAllLocked(runtime))) {
        if (runtime->BufferVmRuntime != NULL)
            AGXW_QUEUE_NOTE_POISON(runtime->BufferVmRuntime, 31);
        AGXW_QUEUE_NOTE_POISON(state, 32);
        return AgxwQueueDestroyResult(
            adapter, ContextId, 9u,
            (int32_t)STATUS_DEVICE_HARDWARE_ERROR);
    }
    if (runtime->Transaction.state == NTASI_AGX_HEAP_TX_PUBLISHED) {
        if (runtime->FirmwareObserved && !tdr_dma_quiesced && !firmware_gone) {
            /* Drain STATS before quarantining so a PowerOff emitted prior to
             * DestroyContext releases older powered queues without clearing
             * this newly invalidated queue prematurely. */
            (VOID)AgxwCompletionDrainAuxiliaryChannelsLocked(adapter);
            if (agxw_powered_queue_push(
                    &state->PoweredQueues, adapter->HeapSetState,
                    &runtime->Transaction) != AGXW_QUEUE_OK) {
                AGXW_QUEUE_NOTE_POISON(state, 33);
                return AgxwQueueDestroyResult(
                    adapter, ContextId, 10u,
                    (int32_t)STATUS_DEVICE_HARDWARE_ERROR);
            }
        } else {
            result = runtime->FirmwareObserved ?
                ntasi_agx_heap_transaction_retire(
                    adapter->HeapSetState, &runtime->Transaction) :
                ntasi_agx_heap_transaction_discard_unobserved(
                    adapter->HeapSetState, &runtime->Transaction);
            if (result != NTASI_AGX_HEAP_SET_OK) {
                AGXW_QUEUE_NOTE_POISON(state, 33);
                return AgxwQueueDestroyResult(
                    adapter, ContextId, 10u,
                    (int32_t)STATUS_DEVICE_HARDWARE_ERROR);
            }
        }
    } else if (runtime->Transaction.state != NTASI_AGX_HEAP_TX_RETIRED) {
        AGXW_QUEUE_NOTE_POISON(state, 34);
        return AgxwQueueDestroyResult(
            adapter, ContextId, 10u,
            (int32_t)STATUS_DEVICE_HARDWARE_ERROR);
    }
    if (runtime->BufferVmRuntime == NULL) {
        AGXW_QUEUE_NOTE_POISON(state, 35);
        return AgxwQueueDestroyResult(
            adapter, ContextId, 11u,
            (int32_t)STATUS_DEVICE_HARDWARE_ERROR);
    }
    if (runtime->BufferVmTransaction.state ==
        NTASI_AGX_VM_HEAP_TX_PUBLISHED) {
        result = ntasi_agx_vm_heap_transaction_retire(
            &runtime->BufferVmRuntime->Set,
            &runtime->BufferVmTransaction);
        if (result != NTASI_AGX_VM_HEAP_OK) {
            AGXW_QUEUE_NOTE_POISON(runtime->BufferVmRuntime, 36);
            AGXW_QUEUE_NOTE_POISON(state, 37);
            return AgxwQueueDestroyResult(
                adapter, ContextId, 12u,
                (int32_t)STATUS_DEVICE_HARDWARE_ERROR);
        }
    } else if (runtime->BufferVmTransaction.state !=
               NTASI_AGX_VM_HEAP_TX_RETIRED) {
        AGXW_QUEUE_NOTE_POISON(runtime->BufferVmRuntime, 38);
        AGXW_QUEUE_NOTE_POISON(state, 39);
        return AgxwQueueDestroyResult(
            adapter, ContextId, 12u,
            (int32_t)STATUS_DEVICE_HARDWARE_ERROR);
    }
    runtime->Published = FALSE;
    runtime->BufferVmPublished = FALSE;
    result = ntasi_agx_queue_destroy(&state->SubmissionStore, ContextId);
    if (result != NTASI_AGX_QUEUE_OK) {
        AGXW_QUEUE_NOTE_POISON(state, 40);
        return AgxwQueueDestroyResult(
            adapter, ContextId, 13u,
            (int32_t)STATUS_DEVICE_HARDWARE_ERROR);
    }
    runtime->LedgerCreated = FALSE;
    RtlZeroMemory(
        adapter->BarrierTerminalReceipts[ContextId - 1u],
        sizeof(adapter->BarrierTerminalReceipts[ContextId - 1u]));
    state->Queues[ContextId - 1u] = NULL;
    RtlZeroMemory(runtime, sizeof(*runtime));
    ExFreePoolWithTag(runtime, AGXW_QUEUE_RUNTIME_TAG);
    return AgxwQueueDestroyResult(adapter, ContextId, 100u, 0);
}

_Use_decl_annotations_
NTSTATUS AgxwInitializeQueueBackend(PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;

    if (Adapter == NULL || Adapter->QueueBackendState != NULL)
        return STATUS_INVALID_PARAMETER;
    state = (PAGXW_QUEUE_BACKEND_STATE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*state), AGXW_QUEUE_STATE_TAG);
    if (state == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(state, sizeof(*state));
    ntasi_agx_queue_store_init(&state->SubmissionStore);
    ntasi_agx_buffer_slot_allocator_init(&state->BufferSlots);
    agxw_powered_queue_ring_init(&state->PoweredQueues);
    state->NextFirmwareQueueId = 2u;
    ntasi_agx_devctrl_destroy_transaction_init(
        &state->HeapFlushTransaction);
    Adapter->QueueBackendState = state;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwEnableQueueBackend(PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t index;

    if (Adapter == NULL || Adapter->QueueBackendState == NULL ||
        Adapter->HeapSetState == NULL || !Adapter->FirmwareBooted ||
        !Adapter->HardwarePrepared || !Adapter->Started)
        return STATUS_DEVICE_NOT_READY;
    state = Adapter->QueueBackendState;
    if (state->Poisoned || state->Events != NULL ||
        InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        if (state->PendingBacking[index] != NULL)
            return STATUS_DEVICE_BUSY;
    }
    for (index = 0u; index < AGXW_MAX_CONTEXTS; index++) {
        if (state->Queues[index] != NULL)
            return STATUS_DEVICE_BUSY;
    }
    for (index = 1u; index < AGXW_VM_CONTEXT_COUNT; index++) {
        if (state->VmHeaps[index] != NULL)
            return STATUS_DEVICE_BUSY;
    }
    RtlZeroMemory(&Adapter->ContextBackend,
                  sizeof(Adapter->ContextBackend));
    RtlZeroMemory(&Adapter->ContextInfoTemplate,
                  sizeof(Adapter->ContextInfoTemplate));
    Adapter->ContextBackend.context = Adapter;
    Adapter->ContextBackend.create_queue = AgxwQueueCreate;
    Adapter->ContextBackend.destroy_queue = AgxwQueueDestroy;
    Adapter->ContextInfoTemplate.DmaBufferSize =
        AGXW_MAX_CMDBUF_BYTES + (UINT)sizeof(struct agxw_dma_header);
    Adapter->ContextInfoTemplate.DmaBufferSegmentSet =
        AGXW_APERTURE_SEGMENT_SET;
    Adapter->ContextInfoTemplate.DmaBufferPrivateDataSize =
        (UINT)sizeof(struct agxw_submit_private_v4) +
        2u * AGXW_MAX_READ_RANGES_PER_SUBMIT *
            (UINT)sizeof(struct agxw_submit_read_range) +
        AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT *
            (UINT)sizeof(struct agxw_submit_fence_dependency) +
        AGXW_MAX_SYNCS_PER_SUBMIT * (UINT)sizeof(struct agxw_sync);
    Adapter->ContextInfoTemplate.AllocationListSize = 0u;
    Adapter->ContextInfoTemplate.PatchLocationListSize = 0u;
    Adapter->ContextInfoTemplate.Reserved = 0u;
    Adapter->ContextInfoTemplate.Caps.NoPatchingRequired = 1u;
    Adapter->ContextInfoTemplate.Caps.DriverManagesResidency = 0u;
    Adapter->ContextInfoTemplate.Caps.UseIoMmu = 0u;
    Adapter->ContextInfoTemplate.Caps.Reserved = 0u;
    Adapter->ContextInfoTemplate.PagingCompanionNodeId = AGXW_NODE_3D;
    state->Enabled = TRUE;
    Adapter->ContextBackendInstalled = TRUE;
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueRebuildRetainedFirmwareEpochLocked(
    PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_CREATE_WORKSPACE workspace = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    uint32_t context_id;
    uint32_t index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Adapter->AscCpuStarted || Adapter->FirmwareBooted ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || Adapter->HeapSetState == NULL)
        return STATUS_DEVICE_NOT_READY;
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        if (state->PendingBacking[index] != NULL)
            return STATUS_DEVICE_BUSY;
    }
    workspace = (PAGXW_QUEUE_CREATE_WORKSPACE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*workspace),
        AGXW_QUEUE_WORKSPACE_TAG);
    if (workspace == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(workspace, sizeof(*workspace));
    AGXW_QUEUE_NOTE_POISON(state, 41);

    ntasi_agx_queue_store_init(&state->SubmissionStore);
    (VOID)agxw_powered_queue_drain_all(
        &state->PoweredQueues, Adapter->HeapSetState, true);
    /* A physical firmware epoch rebuild resets queue generations and tokens.
     * Invalidate every durable scheduler receipt before any retained queue is
     * recreated, so a numerically repeated identity can never cross epochs. */
    RtlZeroMemory(
        Adapter->BarrierTerminalReceipts,
        sizeof(Adapter->BarrierTerminalReceipts));
    if (state->Events != NULL) {
        PAGXW_QUEUE_EVENT_RUNTIME events = state->Events;

        if (!events->Published ||
            events->Transaction.state != NTASI_AGX_HEAP_TX_PUBLISHED) {
            status = STATUS_INVALID_DEVICE_STATE;
            goto out;
        }
        agxw_queue_event_plan_build(workspace->EventSpecs);
        for (index = 0u; index < AGXW_QUEUE_EVENT_OBJECT_COUNT; index++) {
            status = AgxwQueueAllocationViewLocked(
                Adapter, &events->Transaction.allocations[index],
                workspace->EventSpecs[index].pipe,
                &workspace->EventViews[index]);

            if (!NT_SUCCESS(status))
                goto out;
        }
        if (agxw_queue_event_materialize(
                workspace->EventViews, &events->Config) !=
            AGXW_QUEUE_OK) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out;
        }
        AgxwQueueFlushTransactionLocked(Adapter, &events->Transaction);
        events->FirmwareObserved = FALSE;
    }

    agxw_queue_plan_build(
        workspace->Specs,
        Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION);
    agxw_queue_buffer_plan_build(
        &workspace->Specs[AGXW_QUEUE_OBJECT_COUNT]);
    agxw_queue_buffer_vm_plan_build(workspace->BufferVmSpecs);
    for (context_id = 1u; context_id <= AGXW_MAX_CONTEXTS; context_id++) {
        PAGXW_QUEUE_RUNTIME runtime = state->Queues[context_id - 1u];
        struct agxw_context_slot *context_slot;
        uint32_t generation;

        if (runtime == NULL)
            continue;
        if (!runtime->Published || !runtime->BufferVmPublished ||
            !runtime->LedgerCreated || runtime->QueueId != context_id ||
            runtime->QueueGeneration == 0u ||
            runtime->FirmwareQueueId < 2u ||
            runtime->Transaction.state != NTASI_AGX_HEAP_TX_PUBLISHED ||
            runtime->BufferVmRuntime == NULL ||
            runtime->BufferVmTransaction.state !=
                NTASI_AGX_VM_HEAP_TX_PUBLISHED ||
            runtime->BufferGrowth.prepared || runtime->BufferGrowth.faulted) {
            status = STATUS_INVALID_DEVICE_STATE;
            goto out;
        }
        context_slot = &Adapter->ContextTable.slots[context_id - 1u];
        if (context_slot->state != AGXW_CONTEXT_SLOT_LIVE ||
            !context_slot->backend_materialized ||
            context_slot->context_id != context_id ||
            context_slot->backend_cookie != runtime->QueueGeneration) {
            status = STATUS_INVALID_DEVICE_STATE;
            goto out;
        }
        for (index = 0u; index < AGXW_QUEUE_OBJECT_COUNT; index++) {
            status = AgxwQueueAllocationViewLocked(
                Adapter, &runtime->Transaction.allocations[index],
                workspace->Specs[index].pipe,
                &workspace->Views[index]);

            if (!NT_SUCCESS(status))
                goto out;
        }
        for (index = 0u; index < AGXW_QUEUE_BUFFER_OBJECT_COUNT; index++) {
            status = AgxwQueueAllocationViewLocked(
                Adapter,
                &runtime->Transaction.allocations[
                    AGXW_QUEUE_OBJECT_COUNT + index],
                workspace->Specs[
                    AGXW_QUEUE_OBJECT_COUNT + index].pipe,
                &workspace->BufferViews[index]);

            if (!NT_SUCCESS(status))
                goto out;
        }
        for (index = 0u; index < AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT; index++) {
            status = AgxwQueueBufferVmViewLocked(
                runtime->BufferVmRuntime,
                &runtime->BufferVmTransaction.allocations[index],
                &workspace->BufferVmSpecs[index],
                &workspace->BufferVmViews[index]);

            if (!NT_SUCCESS(status))
                goto out;
            if (index >= 2u) {
                RtlZeroMemory(
                    workspace->BufferVmViews[index].cpu,
                    workspace->BufferVmViews[index].size);
            }
        }
        if (agxw_queue_materialize(
                runtime->FirmwareQueueId,
                runtime->Materialized.config.priority,
                workspace->Views,
                Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION,
                &runtime->Materialized) != AGXW_QUEUE_OK ||
            agxw_queue_buffer_materialize(
                workspace->BufferViews, workspace->BufferVmViews,
                Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION,
                &runtime->BufferMaterialized) != AGXW_QUEUE_OK) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out;
        }
        AgxwQueueFlushTransactionLocked(Adapter, &runtime->Transaction);
        status = AgxwQueueVmHeapFlushTransactionLocked(
            runtime->BufferVmRuntime, &runtime->BufferVmTransaction);
        if (!NT_SUCCESS(status))
            goto out;
        status = AgxwQueueReplayRetainedGrowthLocked(Adapter, runtime);
        if (!NT_SUCCESS(status))
            goto out;
        if (ntasi_agx_queue_create(
                &state->SubmissionStore, context_id,
                NTASI_AGX_G14X_WQ_ENTRY_COUNT, &generation) !=
            NTASI_AGX_QUEUE_OK) {
            status = STATUS_INVALID_DEVICE_STATE;
            goto out;
        }
        runtime->QueueGeneration = generation;
        context_slot->backend_cookie = generation;
        runtime->SubmissionCounter = 0u;
        runtime->ReservedCounterEnd = 0u;
        runtime->ReservedToken = 0u;
        runtime->FirmwareObserved = FALSE;
        runtime->DestroyAcknowledged = FALSE;
        runtime->ContextGarbageSnapshotted = FALSE;
        RtlZeroMemory(&runtime->ContextGarbage,
                      sizeof(runtime->ContextGarbage));
        ntasi_agx_devctrl_destroy_transaction_init(
            &runtime->ContextDestroy);
        ntasi_agx_buffer_slot_queue_init(&runtime->BufferSlot);
        ntasi_agx_queue_tpc_init(&runtime->Tpc);
    }
    ntasi_agx_buffer_slot_allocator_init(&state->BufferSlots);
    ntasi_agx_devctrl_destroy_transaction_init(
        &state->HeapFlushTransaction);
    RtlZeroMemory(&state->HeapFlushGarbage,
                  sizeof(state->HeapFlushGarbage));
    state->HeapFlushGarbageSnapshotted = FALSE;
    /* Keep the backend poisoned. The graph is rebuilt but no fresh firmware
     * has consumed INIT/DevCtrl/Kick yet; the retained restart owner performs
     * one final publication only after ASC, RTKit, UAT magic and initdata are
     * all proven live. */
out:
    RtlZeroMemory(workspace, sizeof(*workspace));
    ExFreePoolWithTag(workspace, AGXW_QUEUE_WORKSPACE_TAG);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwQueuePublishRetainedFirmwareEpochLocked(
    PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0 ||
        !Adapter->AscCpuStarted || !Adapter->FirmwareBooted ||
        !Adapter->RtkitInitialized ||
        !Adapter->RtkitTransportState.rtkit.booted ||
        !Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        Adapter->FirmwareState.started == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || !state->Poisoned)
        return STATUS_DEVICE_NOT_READY;
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        if (state->PendingBacking[index] != NULL)
            return STATUS_DEVICE_BUSY;
    }
    state->Poisoned = FALSE;
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueuePrepareInPlaceFirmwareEpochLocked(
    PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t context_id;
    uint32_t index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->TdrFirmwareHalted, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrInPlaceRecoveryPrepared, 0, 0) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || !state->Poisoned)
        return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(
        Adapter->BarrierTerminalReceipts,
        sizeof(Adapter->BarrierTerminalReceipts));
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        if (state->PendingBacking[index] != NULL)
            return STATUS_DEVICE_BUSY;
    }

    for (context_id = 1u; context_id <= AGXW_MAX_CONTEXTS; context_id++) {
        PAGXW_QUEUE_RUNTIME runtime = state->Queues[context_id - 1u];
        struct agxw_context_slot *context_slot;

        if (runtime == NULL)
            continue;
        context_slot = &Adapter->ContextTable.slots[context_id - 1u];
        if (!runtime->Published || !runtime->BufferVmPublished ||
            !runtime->LedgerCreated || runtime->QueueId != context_id ||
            runtime->QueueGeneration == 0u ||
            runtime->ReservedToken != 0u ||
            runtime->ReservedCounterEnd != 0u ||
            context_slot->state != AGXW_CONTEXT_SLOT_LIVE ||
            !context_slot->backend_materialized ||
            context_slot->context_id != context_id ||
            context_slot->backend_cookie != runtime->QueueGeneration ||
            ntasi_agx_queue_resume_after_halt(
                &state->SubmissionStore, context_id) !=
                NTASI_AGX_QUEUE_OK)
            return STATUS_INVALID_DEVICE_STATE;
        AgxwQueueResetUnpublishedContextDestroyLocked(runtime);
    }
    AgxwQueueResetUnpublishedHeapFlushLocked(state);

    /* Do not clear state->Poisoned here.  halted is still set and the caller
     * has not published either recovery write.  RestartFromTimeout owns the
     * final live-epoch publication after the complete resume handshake. */
    (void)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryPrepared, 1);
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueuePublishInPlaceFirmwareEpochLocked(
    PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->TdrInPlaceRecoveryReady, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrInPlaceRecoveryPrepared, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrFirmwareHalted, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->AcceptedSubmissionCount, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || !state->Poisoned)
        return STATUS_DEVICE_NOT_READY;
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        if (state->PendingBacking[index] != NULL)
            return STATUS_DEVICE_BUSY;
    }
    state->Poisoned = FALSE;
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwQueueReRingPendingDevCtrlDoorbellLocked(
    PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    BOOLEAN pending = FALSE;
    uint32_t index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned ||
        !Adapter->FirmwareBooted || !Adapter->InitdataPublished ||
        !Adapter->RtkitTransportState.rtkit.booted)
        return;
    if (state->HeapFlushTransaction.state == NTASI_AGX_DEVCTRL_DESTROY_SENT) {
        pending = TRUE;
    } else {
        for (index = 0u; index < AGXW_MAX_CONTEXTS; index++) {
            const AGXW_QUEUE_RUNTIME *runtime = state->Queues[index];

            if (runtime != NULL &&
                runtime->ContextDestroy.state ==
                    NTASI_AGX_DEVCTRL_DESTROY_SENT) {
                pending = TRUE;
                break;
            }
        }
    }
    if (pending) {
        (VOID)ntasi_agx_rtkit_transport_send(
            &Adapter->RtkitTransportState, NTASI_AGX_EP_DOORBELL,
            ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL));
    }
}

_Use_decl_annotations_
NTSTATUS AgxwQueueBackendReleaseHeaps(PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t queue;
    uint32_t vm_id;
    uint32_t pending;
    uint32_t heap_class;
    uint32_t block_index;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || Adapter->QueueBackendState == NULL)
        return STATUS_INVALID_PARAMETER;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    state = Adapter->QueueBackendState;
    state->Enabled = FALSE;
    Adapter->ContextBackendInstalled = FALSE;
    RtlZeroMemory(&Adapter->ContextBackend,
                  sizeof(Adapter->ContextBackend));
    RtlZeroMemory(&Adapter->ContextInfoTemplate,
                  sizeof(Adapter->ContextInfoTemplate));
    if (AgxwQueueHeapFlushPendingLocked(state)) {
        status = STATUS_DEVICE_BUSY;
        goto out;
    }
    for (pending = 0u; pending < NTASI_AGX_QUEUE_MAX_SUBMISSIONS;
         pending++) {
        if (state->PendingBacking[pending] != NULL) {
            status = STATUS_DEVICE_BUSY;
            goto out;
        }
    }
    for (queue = 0; queue < AGXW_MAX_CONTEXTS; queue++) {
        PAGXW_QUEUE_RUNTIME runtime = state->Queues[queue];

        if (runtime == NULL)
            continue;
        if (runtime->LedgerCreated) {
            status = STATUS_DEVICE_BUSY;
            goto out;
        }
        if (runtime->BufferVmRuntime == NULL &&
            (runtime->BufferVmTransaction.state ==
                 NTASI_AGX_VM_HEAP_TX_OPEN ||
             runtime->BufferVmTransaction.state ==
                 NTASI_AGX_VM_HEAP_TX_PUBLISHED)) {
            status = STATUS_DEVICE_HARDWARE_ERROR;
            goto out;
        }
        {
            int slot_result = ntasi_agx_buffer_slot_queue_shutdown(
                &runtime->BufferSlot);

            if (slot_result != NTASI_AGX_BUFFER_SLOT_OK) {
                status = slot_result == NTASI_AGX_BUFFER_SLOT_ERR_BUSY ?
                    STATUS_DEVICE_BUSY : STATUS_DEVICE_HARDWARE_ERROR;
                goto out;
            }
        }
        status = AgxwQueueTpcShutdownCollectLocked(runtime);
        if (!NT_SUCCESS(status))
            goto out;
        status = AgxwQueueGrowthRetireAllLocked(runtime);
        if (!NT_SUCCESS(status)) {
            if (runtime->BufferVmRuntime != NULL)
                AGXW_QUEUE_NOTE_POISON(runtime->BufferVmRuntime, 42);
            goto out;
        }
        if (runtime->BufferVmRuntime != NULL &&
            runtime->BufferVmTransaction.state ==
                NTASI_AGX_VM_HEAP_TX_OPEN) {
            if (ntasi_agx_vm_heap_transaction_abort(
                    &runtime->BufferVmRuntime->Set,
                    &runtime->BufferVmTransaction) !=
                NTASI_AGX_VM_HEAP_OK) {
                AGXW_QUEUE_NOTE_POISON(runtime->BufferVmRuntime, 43);
                status = STATUS_DEVICE_HARDWARE_ERROR;
                goto out;
            }
        } else if (runtime->BufferVmRuntime != NULL &&
                   runtime->BufferVmTransaction.state ==
                       NTASI_AGX_VM_HEAP_TX_PUBLISHED) {
            if (ntasi_agx_vm_heap_transaction_retire(
                    &runtime->BufferVmRuntime->Set,
                    &runtime->BufferVmTransaction) !=
                NTASI_AGX_VM_HEAP_OK) {
                AGXW_QUEUE_NOTE_POISON(runtime->BufferVmRuntime, 44);
                status = STATUS_DEVICE_HARDWARE_ERROR;
                goto out;
            }
        }
        runtime->BufferVmPublished = FALSE;
        if (runtime->Transaction.state == NTASI_AGX_HEAP_TX_OPEN) {
            status = AgxwQueueRollbackOpenLocked(
                Adapter, &runtime->Transaction);
            if (!NT_SUCCESS(status))
                goto out;
        } else if (runtime->Transaction.state ==
                   NTASI_AGX_HEAP_TX_PUBLISHED) {
            int result = runtime->FirmwareObserved ?
                ntasi_agx_heap_transaction_retire(
                    Adapter->HeapSetState, &runtime->Transaction) :
                ntasi_agx_heap_transaction_discard_unobserved(
                    Adapter->HeapSetState, &runtime->Transaction);

            if (result != NTASI_AGX_HEAP_SET_OK) {
                status = STATUS_DEVICE_HARDWARE_ERROR;
                goto out;
            }
        }
        state->Queues[queue] = NULL;
        RtlZeroMemory(runtime, sizeof(*runtime));
        ExFreePoolWithTag(runtime, AGXW_QUEUE_RUNTIME_TAG);
    }
    if (Adapter->HeapSetState != NULL &&
        agxw_powered_queue_drain_all(
            &state->PoweredQueues, Adapter->HeapSetState, false) !=
            AGXW_QUEUE_OK) {
        status = STATUS_DEVICE_HARDWARE_ERROR;
        goto out;
    }
    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        PAGXW_QUEUE_VM_HEAP_RUNTIME vm_runtime = state->VmHeaps[vm_id];
        PAGXW_DEVICE vm_device;

        if (vm_runtime == NULL)
            continue;
        /* Drain the alias in the slot being iterated, not whichever device is
         * currently the shared runtime's representative. The representative
         * can have a higher VmId than another alias; detaching it first would
         * clear a future slot and leave the already-visited lower slot live. */
        vm_device = Adapter->UserDevices[vm_id];
        if (vm_device == NULL || vm_device->Magic != AGXW_DEVICE_MAGIC ||
            vm_device->Adapter != Adapter || vm_device->VmId != vm_id) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out;
        }
        status = AgxwQueueVmHeapDestroyLocked(vm_device);
        if (!NT_SUCCESS(status))
            goto out;
    }
    if (state->Events != NULL) {
        PAGXW_QUEUE_EVENT_RUNTIME events = state->Events;
        int result;

        if (events->Published) {
            result = events->FirmwareObserved ?
                ntasi_agx_heap_transaction_retire(
                    Adapter->HeapSetState, &events->Transaction) :
                ntasi_agx_heap_transaction_discard_unobserved(
                    Adapter->HeapSetState, &events->Transaction);
            if (result != NTASI_AGX_HEAP_SET_OK) {
                status = STATUS_DEVICE_HARDWARE_ERROR;
                goto out;
            }
            events->Published = FALSE;
        } else if (events->Transaction.state == NTASI_AGX_HEAP_TX_OPEN) {
            status = AgxwQueueRollbackOpenLocked(
                Adapter, &events->Transaction);
            if (!NT_SUCCESS(status))
                goto out;
        }
        state->Events = NULL;
        RtlZeroMemory(events, sizeof(*events));
        ExFreePoolWithTag(events, AGXW_QUEUE_RUNTIME_TAG);
    }
    for (heap_class = 0; heap_class < NTASI_AGX_HEAP_CLASS_COUNT;
         heap_class++) {
        for (block_index = 0; block_index < NTASI_AGX_HEAP_MAX_BLOCKS;
             block_index++) {
            PAGXW_QUEUE_HEAP_BLOCK block =
                &state->Blocks[heap_class][block_index];

            if (!block->Mapped)
                continue;
            status = AgxwQueueUnmapLocked(
                Adapter, block->Dva, block->Backing.PageCount);
            if (!NT_SUCCESS(status)) {
                AGXW_QUEUE_NOTE_POISON(state, 45);
                goto out;
            }
            block->Mapped = FALSE;
            block->Dva = 0u;
            AgxwQueuePagesRelease(Adapter, &block->Backing);
        }
    }
    ntasi_agx_queue_store_init(&state->SubmissionStore);
    state->Poisoned = FALSE;

out:
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return status;
}

_Use_decl_annotations_
VOID AgxwDestroyQueueBackend(PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;

    if (Adapter == NULL || Adapter->QueueBackendState == NULL)
        return;
    state = Adapter->QueueBackendState;
    if (state->Enabled || state->Events != NULL)
        return;
    RtlZeroMemory(state, sizeof(*state));
    ExFreePoolWithTag(state, AGXW_QUEUE_STATE_TAG);
    Adapter->QueueBackendState = NULL;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueResolveSubmitViewLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    uint32_t VmId, uint32_t ContextGeneration, uint32_t Priority,
    uint64_t UscExecBase, PAGXW_SUBMIT_CONTEXT_VIEW View)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    uint32_t pipe;

    if (View != NULL)
        RtlZeroMemory(View, sizeof(*View));
    if (Adapter == NULL || View == NULL || ContextId == 0u ||
        ContextId > AGXW_MAX_CONTEXTS || QueueGeneration == 0u || VmId == 0u ||
        ContextGeneration == 0u || Priority > 3u || UscExecBase == 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned ||
        InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = state->Queues[ContextId - 1u];
    if (runtime == NULL || !runtime->Published ||
        !runtime->BufferVmPublished || runtime->BufferVmRuntime == NULL ||
        runtime->BufferVmTransaction.state !=
            NTASI_AGX_VM_HEAP_TX_PUBLISHED ||
        !runtime->LedgerCreated ||
        runtime->QueueId != ContextId ||
        runtime->QueueGeneration != QueueGeneration || runtime->VmId != VmId ||
        runtime->FirmwareQueueId < 2u ||
        runtime->Materialized.config.queue_id != runtime->FirmwareQueueId ||
        state->Events == NULL || !state->Events->Published)
        return STATUS_INVALID_HANDLE;

    View->ContextId = ContextId;
    View->ContextGeneration = ContextGeneration;
    View->QueueGeneration = QueueGeneration;
    View->VmId = VmId;
    View->Priority = Priority;
    View->FirmwareQueueId = runtime->FirmwareQueueId;
    View->UscExecBase = UscExecBase;
    View->Queue = runtime->Materialized.config;
    View->Buffer = runtime->BufferMaterialized;
    View->Events = state->Events->Config;
    View->Rings.queue_id = ContextId;
    View->Rings.queue_generation = QueueGeneration;
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        uint32_t first = 4u + pipe * 4u;
        struct agxw_queue_object_view ring;
        struct agxw_queue_object_view ring_state;
        NTSTATUS status;

        status = AgxwQueueAllocationViewLocked(
            Adapter, &runtime->Transaction.allocations[first + 2u],
            (uint8_t)pipe, &ring);
        if (!NT_SUCCESS(status)) {
            RtlZeroMemory(View, sizeof(*View));
            return status;
        }
        status = AgxwQueueAllocationViewLocked(
            Adapter, &runtime->Transaction.allocations[first + 1u],
            (uint8_t)pipe, &ring_state);
        if (!NT_SUCCESS(status)) {
            RtlZeroMemory(View, sizeof(*View));
            return status;
        }
        if (ring.role != AGXW_QUEUE_ROLE_PIPE_RING ||
            ring_state.role != AGXW_QUEUE_ROLE_PIPE_RING_STATE ||
            ring.dva != runtime->Materialized.config.pipes[pipe].ring ||
            ring_state.dva !=
                runtime->Materialized.config.pipes[pipe].ring_state) {
            RtlZeroMemory(View, sizeof(*View));
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        View->Rings.ring[pipe].data = ring.cpu;
        View->Rings.ring[pipe].size = ring.size;
        View->Rings.ring[pipe].dva = ring.dva;
        View->Rings.ring_state[pipe].data = ring_state.cpu;
        View->Rings.ring_state[pipe].size = ring_state.size;
        View->Rings.ring_state[pipe].dva = ring_state.dva;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueQueryPriorEventsLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    bool PriorEvents[2])
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    int result;

    if (PriorEvents != NULL) {
        PriorEvents[0] = false;
        PriorEvents[1] = false;
    }
    if (Adapter == NULL || PriorEvents == NULL || ContextId == 0u ||
        ContextId > AGXW_MAX_CONTEXTS || QueueGeneration == 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned ||
        InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = state->Queues[ContextId - 1u];
    if (runtime == NULL || !runtime->Published || !runtime->LedgerCreated ||
        runtime->QueueId != ContextId ||
        runtime->QueueGeneration != QueueGeneration)
        return STATUS_INVALID_HANDLE;

    result = ntasi_agx_queue_query_prior_events(
        &state->SubmissionStore, ContextId, PriorEvents);
    switch (result) {
    case NTASI_AGX_QUEUE_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_QUEUE_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_QUEUE_ERR_NOT_FOUND:
    case NTASI_AGX_QUEUE_ERR_STALE:
        return STATUS_INVALID_HANDLE;
    case NTASI_AGX_QUEUE_ERR_FAULTED:
        return STATUS_DEVICE_HARDWARE_ERROR;
    case NTASI_AGX_QUEUE_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    case NTASI_AGX_QUEUE_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_QUEUE_ERR_BAD_STATE:
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwQueuePredictInitBufferLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    uint32_t RequiredBlocks, BOOLEAN *NeedInitBuffer)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    BOOLEAN grow;
    BOOLEAN rebind;

    if (NeedInitBuffer != NULL)
        *NeedInitBuffer = FALSE;
    if (Adapter == NULL || NeedInitBuffer == NULL || ContextId == 0u ||
        ContextId > AGXW_MAX_CONTEXTS || QueueGeneration == 0u ||
        RequiredBlocks == 0u ||
        RequiredBlocks > NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = state->Queues[ContextId - 1u];
    if (runtime == NULL || !runtime->Published ||
        !runtime->BufferVmPublished || !runtime->LedgerCreated ||
        runtime->QueueGeneration != QueueGeneration ||
        runtime->BufferGrowth.current_blocks == 0u ||
        runtime->BufferGrowth.prepared || runtime->BufferGrowth.faulted)
        return STATUS_INVALID_HANDLE;
    grow = RequiredBlocks > runtime->BufferGrowth.current_blocks ?
        TRUE : FALSE;
    rebind = ntasi_agx_buffer_slot_scene_would_rebind(
        &state->BufferSlots, &runtime->BufferSlot) ? TRUE : FALSE;
    *NeedInitBuffer = grow || rebind;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueEnsureTvbForRenderLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    uint32_t RequiredBlocks, BOOLEAN *Grew)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;

    if (Adapter == NULL || Grew == NULL || ContextId == 0u ||
        ContextId > AGXW_MAX_CONTEXTS || QueueGeneration == 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = state->Queues[ContextId - 1u];
    if (runtime == NULL || runtime->QueueGeneration != QueueGeneration ||
        !runtime->LedgerCreated)
        return STATUS_INVALID_HANDLE;
    return AgxwQueueEnsureTvbLocked(
        Adapter, runtime, RequiredBlocks, Grew);
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSceneBeginLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    uint32_t *Slot, BOOLEAN *Rebind)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    bool rebind = false;
    int result;

    if (Slot != NULL)
        *Slot = UINT32_MAX;
    if (Rebind != NULL)
        *Rebind = FALSE;
    if (Adapter == NULL || Slot == NULL || Rebind == NULL ||
        ContextId == 0u || ContextId > AGXW_MAX_CONTEXTS ||
        QueueGeneration == 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = state->Queues[ContextId - 1u];
    if (runtime == NULL || runtime->QueueGeneration != QueueGeneration ||
        !runtime->Published || !runtime->BufferVmPublished ||
        !runtime->LedgerCreated || runtime->BufferGrowth.faulted)
        return STATUS_INVALID_HANDLE;
    result = ntasi_agx_buffer_slot_scene_begin(
        &state->BufferSlots, &runtime->BufferSlot, Slot, &rebind);
    if (result == NTASI_AGX_BUFFER_SLOT_OK) {
        *Rebind = rebind ? TRUE : FALSE;
        return STATUS_SUCCESS;
    }
    if (result == NTASI_AGX_BUFFER_SLOT_ERR_BUSY)
        return STATUS_DEVICE_BUSY;
    if (result == NTASI_AGX_BUFFER_SLOT_ERR_CAPACITY)
        return STATUS_INSUFFICIENT_RESOURCES;
    return STATUS_INVALID_DEVICE_STATE;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSceneCompleteLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    uint32_t Slot)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    int result;

    if (Adapter == NULL || ContextId == 0u ||
        ContextId > AGXW_MAX_CONTEXTS || QueueGeneration == 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL)
        return STATUS_DEVICE_NOT_READY;
    runtime = state->Queues[ContextId - 1u];
    if (runtime == NULL || runtime->QueueGeneration != QueueGeneration)
        return STATUS_INVALID_HANDLE;
    result = ntasi_agx_buffer_slot_scene_complete(
        &state->BufferSlots, &runtime->BufferSlot, Slot);
    return result == NTASI_AGX_BUFFER_SLOT_OK ? STATUS_SUCCESS :
                                                STATUS_INVALID_DEVICE_STATE;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSceneInvalidateLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    int result;

    if (Adapter == NULL || ContextId == 0u ||
        ContextId > AGXW_MAX_CONTEXTS || QueueGeneration == 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL)
        return STATUS_DEVICE_NOT_READY;
    runtime = state->Queues[ContextId - 1u];
    if (runtime == NULL || runtime->QueueGeneration != QueueGeneration)
        return STATUS_INVALID_HANDLE;
    result = ntasi_agx_buffer_slot_queue_invalidate(&runtime->BufferSlot);
    return result == NTASI_AGX_BUFFER_SLOT_OK ? STATUS_SUCCESS :
                                                STATUS_INVALID_DEVICE_STATE;
}

static PAGXW_QUEUE_RUNTIME AgxwQueueGenerationRuntimeLocked(
    _In_ PAGXW_ADAPTER Adapter, uint32_t ContextId,
    uint32_t QueueGeneration)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;

    if (Adapter == NULL || ContextId == 0u ||
        ContextId > AGXW_MAX_CONTEXTS || QueueGeneration == 0u)
        return NULL;
    state = Adapter->QueueBackendState;
    if (state == NULL)
        return NULL;
    runtime = state->Queues[ContextId - 1u];
    if (runtime == NULL || runtime->QueueGeneration != QueueGeneration ||
        !runtime->Published || !runtime->BufferVmPublished ||
        !runtime->LedgerCreated)
        return NULL;
    return runtime;
}

_Use_decl_annotations_
uint64_t AgxwQueueTpcCurrentSizeLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration)
{
    PAGXW_QUEUE_RUNTIME runtime = AgxwQueueGenerationRuntimeLocked(
        Adapter, ContextId, QueueGeneration);

    return runtime == NULL ? 0u :
        ntasi_agx_queue_tpc_current_size(&runtime->Tpc);
}

_Use_decl_annotations_
NTSTATUS AgxwQueueTpcPrepareLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    uint64_t SubmissionToken, uint64_t RequiredSize,
    const struct ntasi_agx_vm_heap_transaction_allocation *NewAllocation,
    struct ntasi_agx_vm_heap_transaction_allocation *Selected)
{
    PAGXW_QUEUE_RUNTIME runtime = AgxwQueueGenerationRuntimeLocked(
        Adapter, ContextId, QueueGeneration);
    int result;

    if (runtime == NULL || Selected == NULL)
        return STATUS_INVALID_HANDLE;
    result = ntasi_agx_queue_tpc_prepare(
        &runtime->Tpc, SubmissionToken, RequiredSize, NewAllocation);
    if (result != NTASI_AGX_QUEUE_TPC_OK)
        return AgxwQueueTpcStatus(result);
    result = ntasi_agx_queue_tpc_prepared_allocation(
        &runtime->Tpc, SubmissionToken, Selected);
    if (result != NTASI_AGX_QUEUE_TPC_OK) {
        (void)ntasi_agx_queue_tpc_abort(
            &runtime->Tpc, SubmissionToken);
        return AgxwQueueTpcStatus(result);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueTpcAbortLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    uint64_t SubmissionToken)
{
    PAGXW_QUEUE_RUNTIME runtime = AgxwQueueGenerationRuntimeLocked(
        Adapter, ContextId, QueueGeneration);

    return runtime == NULL ? STATUS_INVALID_HANDLE :
        AgxwQueueTpcStatus(ntasi_agx_queue_tpc_abort(
            &runtime->Tpc, SubmissionToken));
}

_Use_decl_annotations_
NTSTATUS AgxwQueueTpcPublishLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    uint64_t SubmissionToken)
{
    PAGXW_QUEUE_RUNTIME runtime = AgxwQueueGenerationRuntimeLocked(
        Adapter, ContextId, QueueGeneration);

    return runtime == NULL ? STATUS_INVALID_HANDLE :
        AgxwQueueTpcStatus(ntasi_agx_queue_tpc_publish(
            &runtime->Tpc, SubmissionToken));
}

_Use_decl_annotations_
NTSTATUS AgxwQueueTpcCompleteLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    uint64_t SubmissionToken)
{
    PAGXW_QUEUE_RUNTIME runtime = AgxwQueueGenerationRuntimeLocked(
        Adapter, ContextId, QueueGeneration);
    NTSTATUS status;

    if (runtime == NULL)
        return STATUS_INVALID_HANDLE;
    status = AgxwQueueTpcStatus(ntasi_agx_queue_tpc_complete(
        &runtime->Tpc, SubmissionToken));
    if (!NT_SUCCESS(status))
        return status;
    for (;;) {
        struct ntasi_agx_vm_heap_transaction_allocation allocation;
        int result = ntasi_agx_queue_tpc_retirement_peek(
            &runtime->Tpc, &allocation);

        if (result == NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND)
            return STATUS_SUCCESS;
        if (result != NTASI_AGX_QUEUE_TPC_OK ||
            runtime->BufferVmRuntime == NULL ||
            ntasi_agx_vm_heap_allocation_retire(
                &runtime->BufferVmRuntime->Set, &allocation) !=
                NTASI_AGX_VM_HEAP_OK ||
            ntasi_agx_queue_tpc_retirement_confirm(
                &runtime->Tpc, &allocation) != NTASI_AGX_QUEUE_TPC_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

_Use_decl_annotations_
int AgxwQueueCompletionEventPrepareLocked(
    PAGXW_ADAPTER Adapter, const struct ntasi_agx_event_channel_live *Live,
    const struct agxw_completion_store *CompletionStore,
    struct agxw_completion_transaction *Transaction)
{
    PAGXW_QUEUE_BACKEND_STATE state;

    if (Adapter == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned ||
        InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        return AGXW_COMPLETION_ERR_POISONED;
    return agxw_completion_event_prepare(
        &ntasi_agx_ver_g14x, Live, &state->SubmissionStore,
        CompletionStore, Transaction, &state->CompletionScratch);
}

_Use_decl_annotations_
VOID AgxwQueueCompletionTimeoutResetLocked(PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;

    if (Adapter == NULL)
        return;
    state = Adapter->QueueBackendState;
    if (state == NULL)
        return;
    RtlZeroMemory(state->DeferredTimeoutMessage,
                  sizeof(state->DeferredTimeoutMessage));
    state->DeferredTimeoutRptr = 0u;
    state->DeferredTimeoutPollCount = 0u;
    state->DeferredTimeoutIdlePollCount = 0u;
    state->DeferredTimeoutActive = FALSE;
    state->DeferredTimeoutRecoveryComplete = FALSE;
    state->DeferredTimeoutQueueId = 0u;
    state->DeferredTimeoutQueueGeneration = 0u;
    state->DeferredTimeoutTargetStamp = 0u;
    state->DeferredTimeoutEventSlot = 0u;
    state->DeferredTimeoutPipe = 0u;
    state->DeferredTimeoutToken = 0u;
    RtlZeroMemory(state->DeferredTimeoutPipeTargetStamp,
                  sizeof(state->DeferredTimeoutPipeTargetStamp));
    RtlZeroMemory(state->DeferredTimeoutPipeObservedStamp,
                  sizeof(state->DeferredTimeoutPipeObservedStamp));
    RtlZeroMemory(state->DeferredTimeoutPipeEventSlot,
                  sizeof(state->DeferredTimeoutPipeEventSlot));
    state->DeferredTimeoutPipeMask = 0u;
    state->DeferredTimeoutReachedPipeMask = 0u;
    state->DeferredTimeoutRecoveryStart100ns = 0u;
    state->DeferredTimeoutLastProgress100ns = 0u;
}

_Use_decl_annotations_
int AgxwQueueCompletionTimeoutActionLocked(
    PAGXW_ADAPTER Adapter,
    const struct ntasi_agx_event_channel_live *Live,
    const struct agxw_completion_transaction *Transaction,
    AGXW_COMPLETION_TIMEOUT_ACTION *Action)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    enum agxw_completion_timeout_decision decision;
    enum agxw_completion_timeout_grace_result grace_result;
    struct agxw_completion_timeout_grace grace;
    struct agxw_completion_timeout_identity identity;
    bool made_progress = false;
    BOOLEAN same_head;
    int result;

    if (Adapter == NULL || Live == NULL || Transaction == NULL ||
        Action == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    *Action = AgxwCompletionTimeoutApply;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned)
        return AGXW_COMPLETION_ERR_POISONED;
    if (Transaction->state != AGXW_COMPLETION_TRANSACTION_PREPARED)
        return AGXW_COMPLETION_ERR_STATE;
    if (Transaction->completion.event_kind != NTASI_AGX_EVENT_TIMEOUT) {
        AgxwQueueCompletionTimeoutResetLocked(Adapter);
        return AGXW_COMPLETION_OK;
    }

    same_head = state->DeferredTimeoutActive &&
        state->DeferredTimeoutRptr == Transaction->drain.before_rptr &&
        RtlCompareMemory(
            state->DeferredTimeoutMessage, Transaction->drain.message,
            sizeof(state->DeferredTimeoutMessage)) ==
            sizeof(state->DeferredTimeoutMessage);
    if (!same_head) {
        RtlCopyMemory(
            state->DeferredTimeoutMessage, Transaction->drain.message,
            sizeof(state->DeferredTimeoutMessage));
        state->DeferredTimeoutRptr = Transaction->drain.before_rptr;
        state->DeferredTimeoutPollCount = 0u;
        state->DeferredTimeoutIdlePollCount = 0u;
        state->DeferredTimeoutActive = TRUE;
        state->DeferredTimeoutRecoveryComplete = FALSE;
    }

    RtlZeroMemory(&identity, sizeof(identity));
    result = agxw_completion_event_timeout_probe(
        &ntasi_agx_ver_g14x, Live, &state->SubmissionStore, Transaction,
        &decision, &identity);
    if (result != AGXW_COMPLETION_OK) {
        AgxwQueueCompletionTimeoutResetLocked(Adapter);
        return result;
    }
    state->DeferredTimeoutLastSlot =
        (uint32_t)Transaction->drain.result.timeout_slot;
    state->DeferredTimeoutLastObservedStamp = identity.observed_stamp;
    state->DeferredTimeoutLastTargetStamp = identity.target_stamp;
    /* For an unresolved G13 CDM-only timeout, report the scheduler
     * fault with firmware still halted. ResetFromTimeout must see a fresh
     * halted flag before retiring old work. Resuming it here would leave
     * reset waiting for a second halt. A proved adjacent Flag still wins. */
    if (!state->DeferredTimeoutRecoveryComplete &&
        agxw_completion_reset_owns_halt(
            Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION,
            decision, &identity)) {
        AgxwQueueCompletionTimeoutResetLocked(Adapter);
        return AGXW_COMPLETION_OK;
    }
    if (decision == AGXW_COMPLETION_TIMEOUT_UNSCOPED) {
        /* A negative slot is the firmware's global-timeout sentinel. Asahi
         * still resumes the halted firmware; only culprit attribution is
         * unavailable. Recover this exact ring head once, then preserve the
         * fatal outcome if the same unscoped TIMEOUT remains after resume. */
        if (!state->DeferredTimeoutRecoveryComplete) {
            *Action = AgxwCompletionTimeoutRecover;
            return AGXW_COMPLETION_OK;
        }
        AgxwQueueCompletionTimeoutResetLocked(Adapter);
        return AGXW_COMPLETION_OK;
    }
    if (decision != AGXW_COMPLETION_TIMEOUT_MISMATCH) {
        if (!same_head) {
            state->DeferredTimeoutQueueId = identity.queue_id;
            state->DeferredTimeoutQueueGeneration =
                identity.queue_generation;
            state->DeferredTimeoutTargetStamp = identity.target_stamp;
            state->DeferredTimeoutEventSlot = identity.event_slot;
            state->DeferredTimeoutPipe = identity.pipe;
            state->DeferredTimeoutToken = identity.token;
            RtlCopyMemory(state->DeferredTimeoutPipeTargetStamp,
                          identity.pipe_target_stamp,
                          sizeof(state->DeferredTimeoutPipeTargetStamp));
            RtlCopyMemory(state->DeferredTimeoutPipeObservedStamp,
                          identity.pipe_observed_stamp,
                          sizeof(state->DeferredTimeoutPipeObservedStamp));
            RtlCopyMemory(state->DeferredTimeoutPipeEventSlot,
                          identity.pipe_event_slot,
                          sizeof(state->DeferredTimeoutPipeEventSlot));
            state->DeferredTimeoutPipeMask = identity.pipe_mask;
            RtlZeroMemory(&grace, sizeof(grace));
            agxw_completion_timeout_grace_init(&grace, &identity);
            RtlCopyMemory(state->DeferredTimeoutPipeObservedStamp,
                          grace.observed_stamp,
                          sizeof(state->DeferredTimeoutPipeObservedStamp));
            state->DeferredTimeoutReachedPipeMask =
                grace.reached_pipe_mask;
        } else if (state->DeferredTimeoutQueueId != identity.queue_id ||
                   state->DeferredTimeoutQueueGeneration !=
                       identity.queue_generation ||
                   state->DeferredTimeoutTargetStamp !=
                       identity.target_stamp ||
                   state->DeferredTimeoutEventSlot != identity.event_slot ||
                   state->DeferredTimeoutPipe != identity.pipe ||
                   state->DeferredTimeoutToken != identity.token ||
                   state->DeferredTimeoutPipeMask != identity.pipe_mask ||
                   RtlCompareMemory(
                       state->DeferredTimeoutPipeTargetStamp,
                       identity.pipe_target_stamp,
                       sizeof(state->DeferredTimeoutPipeTargetStamp)) !=
                       sizeof(state->DeferredTimeoutPipeTargetStamp) ||
                   RtlCompareMemory(
                       state->DeferredTimeoutPipeEventSlot,
                       identity.pipe_event_slot,
                       sizeof(state->DeferredTimeoutPipeEventSlot)) !=
                       sizeof(state->DeferredTimeoutPipeEventSlot)) {
            if (state->DeferredTimeoutMismatchCount != UINT32_MAX)
                state->DeferredTimeoutMismatchCount++;
            AgxwQueueCompletionTimeoutResetLocked(Adapter);
            return AGXW_COMPLETION_OK;
        }
    }
    /* A definitive, identity-pinned Flag in this acquired snapshot wins at
     * the grace boundary.  The inactivity/deadline policy governs WAIT only;
     * it must never rewrite already-proved completion as a timeout. */
    if (decision == AGXW_COMPLETION_TIMEOUT_SUPERSEDED) {
        if (!state->DeferredTimeoutRecoveryComplete) {
            *Action = AgxwCompletionTimeoutRecover;
            return AGXW_COMPLETION_OK;
        }
        *Action = AgxwCompletionTimeoutDiscard;
        return AGXW_COMPLETION_OK;
    }
    if (decision == AGXW_COMPLETION_TIMEOUT_MISMATCH) {
        if (state->DeferredTimeoutMismatchCount != UINT32_MAX)
            state->DeferredTimeoutMismatchCount++;
        AgxwQueueCompletionTimeoutResetLocked(Adapter);
        return AGXW_COMPLETION_OK;
    }
    if (!state->DeferredTimeoutRecoveryComplete) {
        *Action = AgxwCompletionTimeoutRecover;
        return AGXW_COMPLETION_OK;
    }
    RtlZeroMemory(&grace, sizeof(grace));
    grace.recovery_start_100ns =
        state->DeferredTimeoutRecoveryStart100ns;
    grace.last_progress_100ns =
        state->DeferredTimeoutLastProgress100ns;
    grace.poll_count = state->DeferredTimeoutPollCount;
    grace.idle_poll_count = state->DeferredTimeoutIdlePollCount;
    RtlCopyMemory(grace.observed_stamp,
                  state->DeferredTimeoutPipeObservedStamp,
                  sizeof(grace.observed_stamp));
    grace.reached_pipe_mask = state->DeferredTimeoutReachedPipeMask;
    grace_result = agxw_completion_timeout_grace_update(
        &grace, &identity, KeQueryInterruptTime(),
        AGXW_QUEUE_TIMEOUT_INACTIVITY_100NS,
        AGXW_QUEUE_TIMEOUT_ABSOLUTE_100NS, &made_progress);
    state->DeferredTimeoutRecoveryStart100ns =
        grace.recovery_start_100ns;
    state->DeferredTimeoutLastProgress100ns =
        grace.last_progress_100ns;
    state->DeferredTimeoutPollCount = grace.poll_count;
    state->DeferredTimeoutIdlePollCount = grace.idle_poll_count;
    RtlCopyMemory(state->DeferredTimeoutPipeObservedStamp,
                  grace.observed_stamp,
                  sizeof(state->DeferredTimeoutPipeObservedStamp));
    state->DeferredTimeoutReachedPipeMask = grace.reached_pipe_mask;
    state->DeferredTimeoutLastReachedPipeMask =
        state->DeferredTimeoutReachedPipeMask;
    RtlCopyMemory(state->DeferredTimeoutLastPipeObservedStamp,
                  state->DeferredTimeoutPipeObservedStamp,
                  sizeof(state->DeferredTimeoutLastPipeObservedStamp));
    if (grace_result == AGXW_COMPLETION_TIMEOUT_GRACE_MISMATCH) {
        if (state->DeferredTimeoutMismatchCount != UINT32_MAX)
            state->DeferredTimeoutMismatchCount++;
        AgxwQueueCompletionTimeoutResetLocked(Adapter);
        return AGXW_COMPLETION_OK;
    }
    if (grace_result == AGXW_COMPLETION_TIMEOUT_GRACE_EXPIRED) {
        if (state->DeferredTimeoutExpireCount != UINT32_MAX)
            state->DeferredTimeoutExpireCount++;
        AgxwQueueCompletionTimeoutResetLocked(Adapter);
        return AGXW_COMPLETION_OK;
    }
    if (state->DeferredTimeoutDeferCount != UINT32_MAX)
        state->DeferredTimeoutDeferCount++;
    *Action = AgxwCompletionTimeoutDefer;
    return AGXW_COMPLETION_OK;
}

_Use_decl_annotations_
int AgxwQueueCompletionTimeoutDiscardLocked(
    PAGXW_ADAPTER Adapter, struct ntasi_agx_event_channel_live *Live,
    struct agxw_completion_transaction *Transaction)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    int result;

    if (Adapter == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned)
        return AGXW_COMPLETION_ERR_POISONED;
    result = agxw_completion_event_timeout_discard(
        &ntasi_agx_ver_g14x, Live, &state->SubmissionStore, Transaction);
    if (result == AGXW_COMPLETION_OK &&
        state->DeferredTimeoutSupersedeCount != UINT32_MAX)
        state->DeferredTimeoutSupersedeCount++;
    AgxwQueueCompletionTimeoutResetLocked(Adapter);
    return result;
}

_Use_decl_annotations_
VOID AgxwQueueCompletionTimeoutRecoveryResultLocked(
    PAGXW_ADAPTER Adapter, NTSTATUS Status,
    const AGXW_RECOVERY_REPORT *Report)
{
    PAGXW_QUEUE_BACKEND_STATE state;

    if (Adapter == NULL || Report == NULL)
        return;
    state = Adapter->QueueBackendState;
    if (state == NULL)
        return;
    if (state->DeferredTimeoutRecoveryAttemptCount != UINT32_MAX)
        state->DeferredTimeoutRecoveryAttemptCount++;
    if (NT_SUCCESS(Status) && Report->Succeeded != FALSE) {
        if (state->DeferredTimeoutRecoverySuccessCount != UINT32_MAX)
            state->DeferredTimeoutRecoverySuccessCount++;
        if (state->DeferredTimeoutActive &&
            !state->DeferredTimeoutRecoveryComplete) {
            state->DeferredTimeoutRecoveryComplete = TRUE;
            state->DeferredTimeoutRecoveryStart100ns =
                KeQueryInterruptTime();
            state->DeferredTimeoutLastProgress100ns =
                state->DeferredTimeoutRecoveryStart100ns;
            state->DeferredTimeoutPollCount = 0u;
            state->DeferredTimeoutIdlePollCount = 0u;
        }
    }
    state->DeferredTimeoutRecoveryLastStatus = Status;
    state->DeferredTimeoutRecoveryLastSucceeded = Report->Succeeded;
    state->DeferredTimeoutRecoveryLastHaltedAtEntry =
        Report->HaltedAtEntry;
    state->DeferredTimeoutRecoveryLastPollCount = Report->PollCount;
    state->DeferredTimeoutRecoveryLastHaltCountAtEntry =
        Report->HaltCountAtEntry;
    state->DeferredTimeoutRecoveryLastHaltCountAtExit =
        Report->HaltCountAtExit;
}

static uint32_t AgxwQueueDiagReadU32(const uint8_t *Data)
{
    uint32_t value;

    RtlCopyMemory(&value, Data, sizeof(value));
    return value;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueVerifyPipeChannelsIdleForInPlaceResumeLocked(
    PAGXW_ADAPTER Adapter)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout *layout;
    PAGXW_INITDATA_ALLOCATION shared;
    NTSTATUS status = STATUS_SUCCESS;
    uint32_t channel_index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    shared = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    if (!shared->PrimaryMapped || shared->Backing.CpuAddress == NULL ||
        shared->Backing.Mdl == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    layout = (struct ntasi_agx_initdata_g14x_v13_5_channel_layout *)
        ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*layout), AGXW_QUEUE_WORKSPACE_TAG);
    if (layout == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (ntasi_agx_initdata_g14x_v13_5_channel_layout_make(layout) !=
        NTASI_AGX_INITDATA_G14X_V13_5_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto out;
    }
    if (shared->Backing.CacheType == MmCached)
        KeFlushIoBuffers(shared->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();

    for (channel_index = 0u;
         channel_index <= NTASI_AGX_INITDATA_CHAN_CL3;
         channel_index++) {
        const struct ntasi_agx_initdata_channel_layout_entry *channel =
            &layout->channels[channel_index];
        const uint8_t *channel_state;
        uint32_t rptr;
        uint32_t wptr;

        if (channel->state_offset > shared->Backing.Size ||
            channel->state_size >
                shared->Backing.Size - channel->state_offset ||
            channel->state_size <
                NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t)) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out;
        }
        channel_state =
            (const uint8_t *)shared->Backing.CpuAddress +
            channel->state_offset;
        rptr = AgxwQueueDiagReadU32(channel_state + NTASI_AGX_CHANSTATE_RPTR);
        wptr = AgxwQueueDiagReadU32(channel_state + NTASI_AGX_CHANSTATE_WPTR);
        if (rptr != wptr) {
            status = STATUS_DEVICE_BUSY;
            goto out;
        }
    }

out:
    ExFreePoolWithTag(layout, AGXW_QUEUE_WORKSPACE_TAG);
    return status;
}

/* How many retained submission backings the trusted TDR reader could even
 * search.  A NOT_RETAINED result is ambiguous without it: zero here means the
 * ledger was already abandoned before the capture ran, while a non-zero count
 * means the ledger was live and the captured DVA simply is not in it. */
_Use_decl_annotations_
uint32_t AgxwQueueCountRetainedSubmissionsLocked(PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t pending;
    uint32_t count = 0u;

    if (Adapter == NULL)
        return 0u;
    state = Adapter->QueueBackendState;
    if (state == NULL)
        return 0u;
    for (pending = 0u; pending < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; pending++) {
        PAGXW_SUBMIT_BACKING backing = state->PendingBacking[pending];

        if (backing == NULL || backing->Token == 0u ||
            !backing->GlobalOpen || !backing->GlobalPublished ||
            backing->GlobalTransaction.state != NTASI_AGX_HEAP_TX_PUBLISHED ||
            backing->GlobalCount == 0u)
            continue;
        count++;
    }
    return count;
}

/* Which submissions dxgkrnl is still waiting on at the moment it declares a
 * timeout.
 *
 * A fence owner is "outstanding" once it has been published (the queue ledger
 * and transport write are durable, so firmware can reach it) and its
 * completion has not yet been reported to the scheduler.  Exactly those are
 * the candidates for the fence that failed to retire.
 *
 * Recorded here rather than in the render/TDR snapshot because the snapshot
 * runs after abandonment: measured 2026-08-19, every post-abandon capture sees
 * an empty ledger (retained_backing_count 0, all four range reads
 * NOT_RETAINED) no matter what was pending when the timeout fired.
 */
_Use_decl_annotations_
VOID AgxwQueueCaptureTimeoutFenceCensusLocked(PAGXW_ADAPTER Adapter)
{
    const struct agxw_completion_store *store;
    uint32_t slot;
    uint32_t outstanding = 0u;
    uint32_t in_progress = 0u;
    uint32_t oldest_slot = 0xffffffffu;
    uint32_t oldest_fence = 0u;
    uint64_t oldest_token = 0u;
    uint32_t oldest_queue = 0u;

    if (Adapter == NULL)
        return;
    store = &Adapter->CompletionStore;
    for (slot = 0u; slot < NTASI_AGX_SUBMISSION_OWNER_MAX; slot++) {
        const struct agxw_completion_fence_owner *owner = &store->fences[slot];

        if (!owner->published)
            continue;
        outstanding++;
        if (owner->notification_in_progress)
            in_progress++;
        /* Tokens are allocated monotonically, so the smallest live token is
         * the oldest unretired submission -- the one a 2s timeout is about. */
        if (oldest_slot == 0xffffffffu || owner->token < oldest_token) {
            oldest_slot = slot;
            oldest_token = owner->token;
            oldest_fence = owner->submission_fence_id;
            oldest_queue = owner->queue_id;
        }
    }

    (void)InterlockedExchange(
        &Adapter->TdrFenceCensusOutstanding, (LONG)outstanding);
    (void)InterlockedExchange(
        &Adapter->TdrFenceCensusNotifyInProgress, (LONG)in_progress);
    (void)InterlockedExchange(
        &Adapter->TdrFenceCensusOldestSlot, (LONG)oldest_slot);
    (void)InterlockedExchange(
        &Adapter->TdrFenceCensusOldestFence, (LONG)oldest_fence);
    (void)InterlockedExchange(
        &Adapter->TdrFenceCensusOldestQueue, (LONG)oldest_queue);
    (void)InterlockedExchange(
        &Adapter->TdrFenceCensusOldestTokenLow, (LONG)(uint32_t)oldest_token);
    (void)InterlockedExchange(
        &Adapter->TdrFenceCensusOldestTokenHigh,
        (LONG)(uint32_t)(oldest_token >> 32));
    /* Paging/present fences ride the legacy notification ring instead of the
     * completion store, so record its depth and head fence here too --
     * otherwise a timeout caused by an unreported paging fence looks
     * identical to no timeout cause at all. */
    {
        KIRQL old_irql;
        uint32_t depth;
        uint32_t head_fence = 0u;

        KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
        depth = Adapter->LegacySchedulerCount;
        if (depth != 0u) {
            head_fence = (uint32_t)Adapter->LegacySchedulerNotifications[
                Adapter->LegacySchedulerHead];
        }
        KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
        (void)InterlockedExchange(
            &Adapter->TdrLegacyNotifyDepth, (LONG)depth);
        (void)InterlockedExchange(
            &Adapter->TdrLegacyNotifyHeadFence, (LONG)head_fence);
    }
    {
        KIRQL old_irql;
        uint32_t depth;
        uint32_t head_fence = 0u;

        KeAcquireSpinLock(&Adapter->LegacySchedulerLock, &old_irql);
        depth = Adapter->PreemptNotificationCount;
        if (depth != 0u) {
            head_fence = (uint32_t)Adapter->PreemptNotifications[
                Adapter->PreemptNotificationHead];
        }
        KeReleaseSpinLock(&Adapter->LegacySchedulerLock, old_irql);
        (void)InterlockedExchange(
            &Adapter->TdrPreemptDepth, (LONG)depth);
        (void)InterlockedExchange(
            &Adapter->TdrPreemptHeadFence, (LONG)head_fence);
    }
    KeMemoryBarrier();
}

_Use_decl_annotations_
int AgxwQueueCopyRetainedSubmissionRangeLocked(
    PAGXW_ADAPTER Adapter, uint16_t Role, uint64_t Dva,
    PVOID Destination, SIZE_T Size)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_SUBMIT_BACKING found_backing = NULL;
    PAGXW_QUEUE_HEAP_BLOCK found_block = NULL;
    const struct ntasi_agx_submission_binding *found_binding = NULL;
    uint64_t heap_base;
    uint64_t heap_end;
    uint8_t heap_class;
    uint64_t end;
    uint32_t pending;

    /* This reader is deliberately narrower than agxw_dma_copy_from_gpu().
     * The latter is an untrusted UMD command-fetch boundary and must continue
     * to reject context 0 and every kernel DVA.  TDR instead reads only a
     * retained, published KMD submission object after either the firmware
     * halt handshake or physical ASC STOP has proven that DMA cannot race the
     * cache invalidation below. */
    if (Adapter == NULL || Destination == NULL || Size == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        (Role != NTASI_AGX_MEMORY_FRAGMENT_WORK &&
         Role != NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ) ||
        Dva > UINT64_MAX - (uint64_t)Size)
        return AGXW_DMA_COPY_ERR_ARGUMENT;
    if (Role == NTASI_AGX_MEMORY_FRAGMENT_WORK) {
        heap_base = NTASI_AGX_HEAP_GPU_RO_BASE;
        heap_end = NTASI_AGX_HEAP_GPU_RO_END;
        heap_class = NTASI_AGX_HEAP_GPU_RO;
    } else {
        heap_base = NTASI_AGX_HEAP_PRIVATE_BASE;
        heap_end = NTASI_AGX_HEAP_PRIVATE_END;
        heap_class = NTASI_AGX_HEAP_PRIVATE;
    }
    end = Dva + (uint64_t)Size;
    if (Dva < heap_base || end > heap_end ||
        (InterlockedCompareExchange(
             &Adapter->TdrFirmwareHalted, 0, 0) == 0 &&
         InterlockedCompareExchange(
             &Adapter->TdrDmaQuiesced, 0, 0) == 0))
        return AGXW_DMA_COPY_ERR_RANGE;

    state = Adapter->QueueBackendState;
    if (state == NULL || Adapter->HeapSetState == NULL)
        return AGXW_DMA_COPY_ERR_READ;
    for (pending = 0u; pending < NTASI_AGX_QUEUE_MAX_SUBMISSIONS;
         pending++) {
        PAGXW_SUBMIT_BACKING backing = state->PendingBacking[pending];
        uint32_t index;

        if (backing == NULL || backing->Token == 0u ||
            !backing->GlobalOpen || !backing->GlobalPublished ||
            backing->GlobalTransaction.state !=
                NTASI_AGX_HEAP_TX_PUBLISHED ||
            backing->GlobalCount == 0u ||
            backing->GlobalCount > NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS ||
            backing->GlobalCount !=
                backing->GlobalTransaction.allocation_count)
            continue;
        for (index = 0u; index < backing->GlobalCount; index++) {
            const struct ntasi_agx_submission_binding *binding =
                &backing->GlobalBindings[index];
            const struct ntasi_agx_heap_transaction_allocation *allocation =
                &backing->GlobalTransaction.allocations[index];
            PAGXW_QUEUE_HEAP_BLOCK block;
            uint64_t binding_end;
            uint64_t block_offset;
            uintptr_t expected_cpu;

            if (binding->role != Role || binding->dva > Dva ||
                binding->size == 0u ||
                binding->size > binding->reserved_size ||
                binding->dva > UINT64_MAX - binding->size) {
                continue;
            }
            binding_end = binding->dva + binding->size;
            if (end > binding_end || Dva - binding->dva > MAXSIZE_T)
                continue;

            /* The convenient binding is not ownership evidence by itself.
             * Cross-check it against the still-published heap transaction and
             * the exact mapped block/CPU alias before exposing any byte. */
            if (allocation->role != Role ||
                allocation->heap_class != binding->memory_class ||
                allocation->heap_class != heap_class ||
                allocation->allocation.dva != binding->dva ||
                allocation->allocation.real_size != binding->reserved_size ||
                binding->lifetime !=
                    NTASI_AGX_MEMORY_LIFETIME_SUBMISSION ||
                binding->reserved != 0u ||
                binding->cpu_address == 0u ||
                allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
                allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS)
                return AGXW_DMA_COPY_ERR_READ;
            block = &state->Blocks[allocation->heap_class]
                                  [allocation->allocation.block];
            if (!block->Mapped || block->Backing.CpuAddress == NULL ||
                block->Backing.Mdl == NULL ||
                allocation->allocation.dva < block->Dva)
                return AGXW_DMA_COPY_ERR_READ;
            block_offset = allocation->allocation.dva - block->Dva;
            if (block_offset > block->Backing.Size ||
                allocation->allocation.real_size >
                    block->Backing.Size - block_offset ||
                block_offset > MAXSIZE_T)
                return AGXW_DMA_COPY_ERR_READ;
            expected_cpu = (uintptr_t)(
                (uint8_t *)block->Backing.CpuAddress +
                (SIZE_T)block_offset);
            if (binding->cpu_address != expected_cpu)
                return AGXW_DMA_COPY_ERR_READ;
            if (found_binding != NULL)
                return AGXW_DMA_COPY_ERR_READ;
            found_backing = backing;
            found_binding = binding;
            found_block = block;
        }
    }
    if (found_backing == NULL || found_binding == NULL ||
        found_block == NULL)
        return AGXW_DMA_COPY_ERR_NOT_RETAINED;

    if (found_block->Backing.CacheType == MmCached)
        KeFlushIoBuffers(found_block->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
    RtlCopyMemory(
        Destination,
        (const uint8_t *)(uintptr_t)found_binding->cpu_address +
            (SIZE_T)(Dva - found_binding->dva),
        Size);
    KeMemoryBarrier();
    return AGXW_DMA_COPY_OK;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueCaptureCompletionProgressLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_completion_transaction *Transaction)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    const struct ntasi_agx_event_completion_action *action = NULL;
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    PAGXW_INITDATA_ALLOCATION shared;
    uint64_t action_token = 0u;
    uint32_t queue_id;
    uint32_t pipe;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL ||
        (Transaction != NULL &&
         Transaction->state != AGXW_COMPLETION_TRANSACTION_PREPARED))
        return STATUS_INVALID_PARAMETER;
    /* Routine FLAG completions do not need to flush/read uncached MmNonCached
     * firmware channel state under exclusive DeviceLock unless full capture
     * diagnostics (level >= 2) are enabled. Always capture faults/timeouts/stalls. */
    if (!AgxwDiagnosticsCaptureEnabled(Adapter) &&
        Transaction != NULL &&
        Transaction->drain.result.kind == NTASI_AGX_EVENT_FLAG) {
        return STATUS_SUCCESS;
    }

    if (Transaction != NULL) {
        (void)InterlockedExchange(&Adapter->CompletionEventKind,
            (LONG)Transaction->drain.result.kind);
        (void)InterlockedExchange(&Adapter->CompletionEventTimeoutCounter,
            (LONG)Transaction->drain.result.timeout_counter);
        (void)InterlockedExchange(&Adapter->CompletionEventTimeoutUnk,
            (LONG)Transaction->drain.result.timeout_unk);
        (void)InterlockedExchange(&Adapter->CompletionEventTimeoutSlot,
            (LONG)Transaction->drain.result.timeout_slot);
        (void)InterlockedExchange(&Adapter->CompletionEventBeforeRptr,
            (LONG)Transaction->drain.before_rptr);
        (void)InterlockedExchange(&Adapter->CompletionEventBeforeWptr,
            (LONG)Transaction->drain.before_wptr);
        (void)InterlockedExchange(&Adapter->CompletionEventActionCount,
            (LONG)Transaction->completion.action_count);

        if (Transaction->completion.action_count != 0u) {
            action = &Transaction->completion.actions[0];
            action_token = action->token;
        }
        (void)InterlockedExchange(&Adapter->CompletionEventActionTokenLow,
            (LONG)action_token);
        (void)InterlockedExchange(&Adapter->CompletionEventActionTokenHigh,
            (LONG)(action_token >> 32));
    }

    queue_id = action != NULL ? action->queue_id :
        (uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitDiagQueueId, 0, 0);
    (void)InterlockedExchange(
        &Adapter->CompletionProgressQueueId, (LONG)queue_id);
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || queue_id == 0u ||
        queue_id > AGXW_MAX_CONTEXTS) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto out;
    }
    runtime = state->Queues[queue_id - 1u];
    if (runtime == NULL || !runtime->Published ||
        runtime->QueueId != queue_id) {
        status = STATUS_INVALID_HANDLE;
        goto out;
    }
    (void)InterlockedExchange(&Adapter->CompletionProgressQueueGeneration,
        (LONG)runtime->QueueGeneration);
    (void)InterlockedExchange(&Adapter->CompletionProgressPriority,
        (LONG)runtime->Materialized.config.priority);
    if (action != NULL &&
        action->queue_generation != runtime->QueueGeneration) {
        status = STATUS_INVALID_HANDLE;
        goto out;
    }
    if (runtime->Materialized.config.priority >=
            NTASI_AGX_CHANNEL_PUBLISH_PRIORITY_COUNT ||
        ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout) !=
            NTASI_AGX_INITDATA_G14X_V13_5_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto out;
    }
    shared = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    if (!shared->PrimaryMapped || shared->Backing.CpuAddress == NULL ||
        shared->Backing.Mdl == NULL) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto out;
    }
    if (shared->Backing.CacheType == MmCached)
        KeFlushIoBuffers(shared->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();

    for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        const struct ntasi_agx_initdata_channel_layout_entry *channel;
        struct agxw_queue_object_view ring_state;
        const struct ntasi_agx_heap_transaction_allocation *allocation;
        PAGXW_QUEUE_HEAP_BLOCK block;
        uint32_t channel_index =
            runtime->Materialized.config.priority *
                NTASI_AGX_QUEUE_PIPE_COUNT + pipe;
        uint32_t first = 4u + pipe * 4u;
        uint8_t *channel_state;

        if (channel_index > NTASI_AGX_INITDATA_CHAN_CL3 ||
            first + 1u >= runtime->Transaction.allocation_count) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out;
        }
        channel = &layout.channels[channel_index];
        if (channel->state_offset > shared->Backing.Size ||
            channel->state_size >
                shared->Backing.Size - channel->state_offset ||
            channel->state_size <
                NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t)) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out;
        }
        channel_state = (uint8_t *)shared->Backing.CpuAddress +
                        channel->state_offset;
        (void)InterlockedExchange(&Adapter->CompletionPipeChannelRptr[pipe],
            (LONG)AgxwQueueDiagReadU32(
                channel_state + NTASI_AGX_CHANSTATE_RPTR));
        (void)InterlockedExchange(&Adapter->CompletionPipeChannelWptr[pipe],
            (LONG)AgxwQueueDiagReadU32(
                channel_state + NTASI_AGX_CHANSTATE_WPTR));

        allocation = &runtime->Transaction.allocations[first + 1u];
        if (allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out;
        }
        block = &state->Blocks[allocation->heap_class]
                              [allocation->allocation.block];
        if (block->Backing.Mdl != NULL &&
            block->Backing.CacheType == MmCached)
            KeFlushIoBuffers(block->Backing.Mdl, TRUE, TRUE);
        KeMemoryBarrier();
        status = AgxwQueueAllocationViewLocked(
            Adapter, allocation, (uint8_t)pipe, &ring_state);
        if (!NT_SUCCESS(status) ||
            ring_state.role != AGXW_QUEUE_ROLE_PIPE_RING_STATE ||
            ring_state.size < NTASI_AGX_QPTR_WPTR + sizeof(uint32_t)) {
            if (NT_SUCCESS(status))
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto out;
        }
        (void)InterlockedExchange(&Adapter->CompletionWorkQueueDoneptr[pipe],
            (LONG)AgxwQueueDiagReadU32(
                ring_state.cpu + NTASI_AGX_QPTR_DONEPTR));
        (void)InterlockedExchange(&Adapter->CompletionWorkQueueRptr[pipe],
            (LONG)AgxwQueueDiagReadU32(
                ring_state.cpu + NTASI_AGX_QPTR_RPTR));
        (void)InterlockedExchange(&Adapter->CompletionWorkQueueWptr[pipe],
            (LONG)AgxwQueueDiagReadU32(
                ring_state.cpu + NTASI_AGX_QPTR_WPTR));
    }

out:
    (void)InterlockedExchange(
        &Adapter->CompletionProgressStatus, (LONG)status);
    return status;
}

_Use_decl_annotations_
int AgxwQueueCompletionEventApplyLocked(
    PAGXW_ADAPTER Adapter, struct ntasi_agx_event_channel_live *Live,
    struct agxw_completion_store *CompletionStore,
    struct agxw_completion_transaction *Transaction)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    int result;

    if (Adapter == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned)
        return AGXW_COMPLETION_ERR_POISONED;
    /* Fault/timeout/channel-error preparation is terminal evidence.  Clear
     * any earlier success receipt before applying it, including on an apply
     * failure that poisons the backend. A retry may lose an optimization but
     * can never reuse a receipt across recovery. */
    if (Transaction != NULL &&
        Transaction->state == AGXW_COMPLETION_TRANSACTION_PREPARED) {
        uint32_t queue_index;

        for (queue_index = 0u;
             queue_index < NTASI_AGX_QUEUE_MAX_LOGICAL; queue_index++) {
            if (Transaction->completion.fault_queue[queue_index] != 0u) {
                RtlZeroMemory(
                    Adapter->BarrierTerminalReceipts[queue_index],
                    sizeof(Adapter->BarrierTerminalReceipts[queue_index]));
            }
        }
        if (Transaction->completion.event_kind ==
                NTASI_AGX_EVENT_CHANNEL_ERROR &&
            Transaction->completion.channel_queue_id != 0u &&
            Transaction->completion.channel_queue_id <=
                NTASI_AGX_QUEUE_MAX_LOGICAL) {
            queue_index =
                Transaction->completion.channel_queue_id - 1u;
            RtlZeroMemory(
                Adapter->BarrierTerminalReceipts[queue_index],
                sizeof(Adapter->BarrierTerminalReceipts[queue_index]));
        }
    }
    result = agxw_completion_event_apply(
        &ntasi_agx_ver_g14x, Live, &state->SubmissionStore,
        CompletionStore, Transaction);
    if (result == AGXW_COMPLETION_ERR_POISONED)
        AGXW_QUEUE_NOTE_POISON(state, 46);
    return result;
}

_Use_decl_annotations_
int AgxwQueueCompletionNotificationBeginLocked(
    PAGXW_ADAPTER Adapter, struct agxw_completion_store *CompletionStore,
    struct agxw_completion_notification *Notification)
{
    PAGXW_QUEUE_BACKEND_STATE state;

    if (Adapter == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled)
        return AGXW_COMPLETION_ERR_POISONED;
    return agxw_completion_notification_begin(
        &state->SubmissionStore, CompletionStore, Notification);
}

_Use_decl_annotations_
BOOLEAN AgxwQueueHasPendingCompletionOutcomeLocked(PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t index;

    if (Adapter == NULL)
        return FALSE;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled)
        return FALSE;
    /* Only test presence here. Notification begin selects the oldest token
     * and must see stale generations as errors, not an empty queue. Avoid
     * copying the sync payload or scanning past the first terminal record. */
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        const struct ntasi_agx_queue_record *record =
            &state->SubmissionStore.records[index];

        if (record->state == NTASI_AGX_QUEUE_RECORD_RETIRED ||
            record->state == NTASI_AGX_QUEUE_RECORD_FAILED)
            return TRUE;
    }
    return FALSE;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSnapshotBarrierTerminalLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_completion_notification *Notification,
    uint32_t TargetStamp[NTASI_AGX_QUEUE_PIPE_COUNT],
    uint8_t *PipeMask)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    const struct ntasi_agx_submission_owner_record *owner;
    const struct agxw_completion_fence_owner *fence;
    const struct ntasi_agx_queue_record *found = NULL;
    uint32_t index;

    if (TargetStamp != NULL)
        RtlZeroMemory(
            TargetStamp,
            sizeof(uint32_t) * NTASI_AGX_QUEUE_PIPE_COUNT);
    if (PipeMask != NULL)
        *PipeMask = 0u;
    if (Adapter == NULL || Notification == NULL || TargetStamp == NULL ||
        PipeMask == NULL || Notification->token == 0u ||
        Notification->queue_id == 0u ||
        Notification->queue_id > NTASI_AGX_QUEUE_MAX_LOGICAL ||
        Notification->queue_generation == 0u ||
        Notification->owner_slot >= NTASI_AGX_SUBMISSION_OWNER_MAX ||
        !Notification->succeeded ||
        Notification->fault != NTASI_AGX_QUEUE_FAULT_NONE)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned)
        return STATUS_DEVICE_NOT_READY;
    owner = &Adapter->CompletionStore.owners.records[
        Notification->owner_slot];
    fence = &Adapter->CompletionStore.fences[Notification->owner_slot];
    /* This snapshot is the sole bridge from the live terminal ledgers to a
     * durable elision receipt. Prove the exact owner and WDDM fence while
     * notification_begin still holds them; commit deliberately releases and
     * zeroes both records after dxgkrnl accepts the notification. */
    if (owner->state != NTASI_AGX_SUBMISSION_OWNER_TERMINAL ||
        owner->token != Notification->token ||
        owner->queue_id != Notification->queue_id ||
        owner->queue_generation != Notification->queue_generation ||
        !owner->succeeded ||
        owner->fault != NTASI_AGX_QUEUE_FAULT_NONE ||
        fence->token != Notification->token ||
        fence->queue_id != Notification->queue_id ||
        fence->queue_generation != Notification->queue_generation ||
        fence->submission_fence_id != Notification->submission_fence_id ||
        !fence->published || !fence->notification_in_progress)
        return STATUS_INVALID_DEVICE_STATE;
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        const struct ntasi_agx_queue_record *record =
            &state->SubmissionStore.records[index];

        if (record->token != Notification->token ||
            record->queue_id != Notification->queue_id ||
            record->queue_generation != Notification->queue_generation)
            continue;
        if (found != NULL ||
            record->state != NTASI_AGX_QUEUE_RECORD_RETIRED ||
            record->pipe_mask == 0u ||
            record->pipe_done_mask != record->pipe_mask)
            return STATUS_INVALID_DEVICE_STATE;
        found = record;
    }
    if (found == NULL)
        return STATUS_NOT_FOUND;
    for (index = 0u; index < NTASI_AGX_QUEUE_PIPE_COUNT; index++)
        TargetStamp[index] = found->target_stamp[index];
    *PipeMask = found->pipe_mask;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
int AgxwQueueCompletionNotificationCommitLocked(
    PAGXW_ADAPTER Adapter, struct agxw_completion_store *CompletionStore,
    const struct agxw_completion_notification *Notification)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    int result;

    if (Adapter == NULL)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled)
        return AGXW_COMPLETION_ERR_POISONED;
    result = agxw_completion_notification_commit(
        &state->SubmissionStore, CompletionStore, Notification);
    if (result == AGXW_COMPLETION_ERR_POISONED)
        AGXW_QUEUE_NOTE_POISON(state, 47);
    else if (result == AGXW_COMPLETION_OK) {
        /* This is where a pipe's event slot is actually released, so it is the
         * exact edge a submit blocked on prior-event retirement is waiting
         * for. Signalling here replaces an 8.15 ms timer round-trip with a
         * wake on the completion the doorbell interrupt already delivered.
         * KeSetEvent is legal at <= DISPATCH_LEVEL; this path runs at PASSIVE
         * holding DeviceLock. */
        (VOID)KeSetEvent(
            &Adapter->PriorEventRetirementEvent, IO_NO_INCREMENT, FALSE);
    }
    return result;
}

_Use_decl_annotations_
NTSTATUS AgxwQueuePublishBarrierTerminalReceiptsLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_completion_notification *Notification,
    const uint32_t TargetStamp[NTASI_AGX_QUEUE_PIPE_COUNT],
    uint8_t PipeMask, BOOLEAN SchedulerNotified, BOOLEAN LedgerCommitted)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    const struct ntasi_agx_queue_state *queue;
    struct agxw_barrier_terminal_receipt next[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t pipe;

    if (Adapter == NULL || Notification == NULL || TargetStamp == NULL ||
        Notification->token == 0u || Notification->queue_id == 0u ||
        Notification->queue_id > AGXW_MAX_CONTEXTS ||
        Notification->queue_generation == 0u || PipeMask == 0u ||
        (PipeMask & ~NTASI_AGX_QUEUE_PIPE_ALL_BITS) != 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned)
        return STATUS_DEVICE_NOT_READY;
    queue = &state->SubmissionStore.queues[Notification->queue_id - 1u];
    if (!queue->in_use || queue->faulted ||
        queue->generation != Notification->queue_generation)
        return STATUS_INVALID_HANDLE;
    RtlZeroMemory(next, sizeof(next));
    for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if ((PipeMask & (1u << pipe)) == 0u)
            continue;
        if (!agxw_barrier_terminal_receipt_publish(
                &next[pipe], Notification->token,
                Notification->submission_fence_id,
                Notification->queue_id, Notification->queue_generation,
                TargetStamp[pipe], pipe,
                SchedulerNotified ? true : false,
                LedgerCommitted ? true : false,
                Notification->succeeded,
                Notification->fault != NTASI_AGX_QUEUE_FAULT_NONE))
            return STATUS_INVALID_DEVICE_STATE;
    }
    /* Build the complete receipt set first, then publish each exact pipe.
     * DeviceLock excludes readers, so no observer can see a partial
     * multi-pipe terminal. */
    for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        if ((PipeMask & (1u << pipe)) != 0u) {
            Adapter->BarrierTerminalReceipts
                [Notification->queue_id - 1u][pipe] = next[pipe];
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
int AgxwQueueCompletionFailAllLocked(
    PAGXW_ADAPTER Adapter, enum ntasi_agx_queue_fault Fault)
{
    PAGXW_QUEUE_BACKEND_STATE state;

    if (Adapter == NULL || Fault == NTASI_AGX_QUEUE_FAULT_NONE)
        return AGXW_COMPLETION_ERR_ARGUMENT;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled)
        return AGXW_COMPLETION_ERR_POISONED;
    AgxwQueueCompletionTimeoutResetLocked(Adapter);
    ntasi_agx_queue_fail_all(&state->SubmissionStore, Fault);
    RtlZeroMemory(
        Adapter->BarrierTerminalReceipts,
        sizeof(Adapter->BarrierTerminalReceipts));
    AGXW_QUEUE_NOTE_POISON(state, 48);
    return AGXW_COMPLETION_OK;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueCompletionStampViewLocked(
    PAGXW_ADAPTER Adapter,
    struct ntasi_agx_event_drain_buffer *FirmwareStamps)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    const struct ntasi_agx_heap_transaction_allocation *allocation;
    PAGXW_QUEUE_HEAP_BLOCK block;
    struct agxw_queue_object_view view;
    NTSTATUS status;

    if (FirmwareStamps != NULL)
        RtlZeroMemory(FirmwareStamps, sizeof(*FirmwareStamps));
    if (Adapter == NULL || FirmwareStamps == NULL)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned ||
        state->Events == NULL || !state->Events->Published) {
        /* Name which arm refused.  This gate is the true source of the
         * DEVICE_NOT_READY that the completion drain retries 256 times before
         * declaring the firmware dead -- and "the queue backend is poisoned"
         * and "the Events object was never (re)published" are opposite
         * problems that were indistinguishable from the drain's status. */
        ULONG arm = 0u;

        if (state == NULL) arm |= 1u;
        else {
            if (!state->Enabled) arm |= 2u;
            if (state->Poisoned) arm |= 4u;
            if (state->Events == NULL) arm |= 8u;
            else if (!state->Events->Published) arm |= 16u;
        }
        arm |= ((ULONG)InterlockedCompareExchange(
                    &gAgxwQueuePoisonSite, 0, 0) & 0xFFu) << 8;
        return (NTSTATUS)(AGXW_STATUS_QUEUE_BACKEND_BASE | arm);
    }
    allocation = &state->Events->Transaction.allocations[0];
    status = AgxwQueueAllocationViewLocked(
        Adapter, allocation, AGXW_QUEUE_NO_PIPE, &view);
    if (!NT_SUCCESS(status))
        return status;
    /* EventMsg fired slots carry the per-job stamp_dva written in the shared
     * driver array.  The fw-private array is firmware bookkeeping and is not
     * the observed completion value (AppleAgxGpu completion.c:1474-1481). */
    if (view.role != NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS ||
        view.dva != state->Events->Config.driver_stamps_dva ||
        view.size < NTASI_AGX_EVENT_ARRAY_SIZE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
        allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    block = &state->Blocks[allocation->heap_class]
                          [allocation->allocation.block];
    /* Firmware writes the shared driver-stamp array. Invalidate any cached
     * CPU lines before the PASSIVE event worker decodes observed_stamp. */
    if (block->Backing.CacheType == MmCached) {
        if (block->Backing.Mdl == NULL)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        KeFlushIoBuffers(block->Backing.Mdl, TRUE, TRUE);
    }
    KeMemoryBarrier();
    FirmwareStamps->data = view.cpu;
    FirmwareStamps->size = view.size;
    FirmwareStamps->dva = view.dva;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueDiagReadEventStampPairLocked(
    PAGXW_ADAPTER Adapter, uint32_t EventSlot,
    uint32_t *DriverStamp, uint32_t *FirmwareStamp)
{
    static const uint16_t expected_role[2] = {
        NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS,
        NTASI_AGX_EVENT_MEMORY_FIRMWARE_STAMPS,
    };
    struct agxw_queue_object_view view[2];
    PAGXW_QUEUE_HEAP_BLOCK block[2];
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t index;
    NTSTATUS status;

    if (DriverStamp != NULL)
        *DriverStamp = 0u;
    if (FirmwareStamp != NULL)
        *FirmwareStamp = 0u;
    if (Adapter == NULL || DriverStamp == NULL || FirmwareStamp == NULL ||
        EventSlot >= NTASI_AGX_EVENT_SLOT_COUNT)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Events == NULL ||
        !state->Events->Published ||
        state->Events->Transaction.allocation_count < 2u)
        return STATUS_DEVICE_NOT_READY;

    RtlZeroMemory(view, sizeof(view));
    RtlZeroMemory(block, sizeof(block));
    for (index = 0u; index < 2u; index++) {
        const struct ntasi_agx_heap_transaction_allocation *allocation =
            &state->Events->Transaction.allocations[index];
        uint64_t expected_dva = index == 0u ?
            state->Events->Config.driver_stamps_dva :
            state->Events->Config.firmware_stamps_dva;

        status = AgxwQueueAllocationViewLocked(
            Adapter, allocation, AGXW_QUEUE_NO_PIPE, &view[index]);
        if (!NT_SUCCESS(status))
            return status;
        if (view[index].role != expected_role[index] ||
            view[index].dva != expected_dva ||
            view[index].size < NTASI_AGX_EVENT_ARRAY_SIZE ||
            allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        block[index] = &state->Blocks[allocation->heap_class]
                                      [allocation->allocation.block];
        if (block[index]->Backing.CacheType == MmCached) {
            if (block[index]->Backing.Mdl == NULL)
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            /* Both arrays are firmware-writable. Invalidate the complete
             * cached backing before taking the paired pre-publication sample;
             * this mirrors the completion consumer's device-to-CPU barrier. */
            KeFlushIoBuffers(block[index]->Backing.Mdl, TRUE, TRUE);
        }
    }
    KeMemoryBarrier();
    *DriverStamp = AgxwQueueDiagReadU32(
        view[0].cpu + EventSlot * NTASI_AGX_EVENT_STAMP_SIZE);
    *FirmwareStamp = AgxwQueueDiagReadU32(
        view[1].cpu + EventSlot * NTASI_AGX_EVENT_STAMP_SIZE);
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwQueueBarrierStampBackingInvalidatableLocked(
    _In_ PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    const struct ntasi_agx_heap_transaction_allocation *shared_allocation;
    const struct ntasi_agx_heap_transaction_allocation *private_allocation;
    PAGXW_QUEUE_HEAP_BLOCK shared;
    PAGXW_QUEUE_HEAP_BLOCK private_record;

    if (Adapter == NULL)
        return FALSE;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned ||
        state->Events == NULL || !state->Events->Published ||
        state->Events->Transaction.allocation_count < 2u)
        return FALSE;
    shared_allocation = &state->Events->Transaction.allocations[0];
    private_allocation = &state->Events->Transaction.allocations[1];
    if (shared_allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
        private_allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
        shared_allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS ||
        private_allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS)
        return FALSE;
    shared = &state->Blocks[shared_allocation->heap_class]
                           [shared_allocation->allocation.block];
    private_record = &state->Blocks[private_allocation->heap_class]
                                  [private_allocation->allocation.block];

    /* agxw_queue_event_plan_build pins the shared DRIVER stamps noncached and
     * the firmware-private stamps cached.  The latter must have an MDL so the
     * paired reader below can perform a real device-to-CPU invalidation. */
    return shared->Backing.CacheType != MmCached &&
           private_record->Backing.CacheType == MmCached &&
           private_record->Backing.Mdl != NULL;
}

_Use_decl_annotations_
VOID AgxwQueueElideRedundantPriorBarriersLocked(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration,
    struct ntasi_agx_submit_plan *Plan)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    const struct ntasi_agx_queue_store *submission_store = NULL;
    struct ntasi_agx_queue_state *queue = NULL;
    uint32_t command_index;

    if (Adapter == NULL || Plan == NULL || ContextId == 0u ||
        ContextId > NTASI_AGX_QUEUE_MAX_LOGICAL || QueueGeneration == 0u)
        return;
    state = Adapter->QueueBackendState;
    if (state != NULL && state->Enabled && !state->Poisoned) {
        struct ntasi_agx_queue_state *candidate =
            &state->SubmissionStore.queues[ContextId - 1u];

        if (candidate->in_use && !candidate->faulted &&
            candidate->generation == QueueGeneration)
            queue = candidate;
        submission_store = &state->SubmissionStore;
    }

    for (command_index = 0u;
         command_index < Plan->hardware_command_count; command_index++) {
        struct ntasi_agx_submit_hw_command *command =
            &Plan->commands[command_index];
        uint32_t kind;

        for (kind = 0u; kind < 2u; kind++) {
            struct agxw_barrier_source_snapshot snapshot;
            enum agxw_barrier_elision_reason reason =
                AGXW_BARRIER_ELISION_REASON_NONE;
            uint8_t original_mask = command->explicit_barrier_mask;
            uint32_t source_pipe = kind == 0u ? 1u : 2u;
            const struct agxw_barrier_terminal_receipt *receipt = NULL;
            BOOLEAN elided;

            if ((original_mask & (uint8_t)(1u << kind)) == 0u)
                continue;
            RtlZeroMemory(&snapshot, sizeof(snapshot));
            snapshot.source_queue_id = ContextId;
            snapshot.source_queue_generation = QueueGeneration;
            snapshot.source_pipe = (uint8_t)source_pipe;
            snapshot.source_slot = NTASI_AGX_QUEUE_NO_SLOT;
            if (ContextId <= AGXW_MAX_CONTEXTS) {
                receipt = &Adapter->BarrierTerminalReceipts
                    [ContextId - 1u][source_pipe];
                snapshot.source_terminal_token = receipt->token;
                snapshot.source_scheduler_fence_id =
                    receipt->scheduler_fence_id;
            }
            if (command->explicit_barrier_index[kind] == 0u &&
                queue != NULL) {
                const struct ntasi_agx_queue_pipe_state *source =
                    &queue->pipes[source_pipe];
                NTSTATUS stamp_status;

                snapshot.source_slot = source->event_slot;
                snapshot.source_target_stamp = source->submitted_stamp;
                if (source->event_slot < NTASI_AGX_EVENT_SLOT_COUNT &&
                    AgxwQueueBarrierStampBackingInvalidatableLocked(
                        Adapter)) {
                    stamp_status = AgxwQueueDiagReadEventStampPairLocked(
                        Adapter, source->event_slot,
                        &snapshot.driver_stamp,
                        &snapshot.firmware_stamp);
                    snapshot.backing_invalidated =
                        NT_SUCCESS(stamp_status) ? true : false;
                }
            }

            (void)InterlockedIncrement(
                &Adapter->SubmitBarrierElisionAttemptCount);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionOriginalMask,
                (LONG)original_mask);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionLastCommandIndex,
                (LONG)command_index);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionLastKind, (LONG)kind);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionSourceQueue,
                (LONG)snapshot.source_queue_id);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionSourceGeneration,
                (LONG)snapshot.source_queue_generation);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionSourcePipe,
                (LONG)snapshot.source_pipe);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionSourceSlot,
                (LONG)snapshot.source_slot);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionSourceTargetStamp,
                (LONG)snapshot.source_target_stamp);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionSourceDriverStamp,
                (LONG)snapshot.driver_stamp);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionSourceFirmwareStamp,
                (LONG)snapshot.firmware_stamp);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionSourceTokenLow,
                (LONG)(uint32_t)snapshot.source_terminal_token);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionSourceTokenHigh,
                (LONG)(uint32_t)(snapshot.source_terminal_token >> 32));
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionSourceSchedulerFence,
                (LONG)snapshot.source_scheduler_fence_id);

            elided = agxw_barrier_elision_apply(
                Plan, command_index, kind, &snapshot,
                submission_store,
                receipt,
                &reason) ? TRUE : FALSE;
            if (elided)
                (void)InterlockedIncrement(
                    &Adapter->SubmitBarrierElisionCount);
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionPostMask,
                (LONG)command->explicit_barrier_mask);
            /* Publish the reason last so readers never pair a fresh reason
             * with the previous proof's source identity or stamps. */
            KeMemoryBarrier();
            (void)InterlockedExchange(
                &Adapter->SubmitBarrierElisionLastReason, (LONG)reason);
        }
    }
}

struct agxw_queue_heap_scan_census {
    uint64_t calls;
    uint64_t node_scans;
    uint64_t gap_scans;
    uint64_t free_slot_scans;
};

static VOID AgxwQueueHeapScanCensusRead(
    _In_reads_(HeapCount) const struct ntasi_agx_heap *Heaps,
    uint32_t HeapCount,
    _Out_ struct agxw_queue_heap_scan_census *Census)
{
    uint32_t index;

    RtlZeroMemory(Census, sizeof(*Census));
    for (index = 0u; index < HeapCount; index++) {
        Census->calls += Heaps[index].reserve_calls;
        Census->node_scans += Heaps[index].reserve_node_scans;
        Census->gap_scans += Heaps[index].reserve_gap_scans;
        Census->free_slot_scans += Heaps[index].reserve_free_slot_scans;
    }
}

static VOID AgxwQueueHeapScanCensusRecord(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_queue_heap_scan_census *Before,
    _In_ const struct agxw_queue_heap_scan_census *After)
{
    if (!AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    (VOID)InterlockedExchangeAdd64(
        &Adapter->HeapReserveCalls,
        (LONG64)(After->calls - Before->calls));
    (VOID)InterlockedExchangeAdd64(
        &Adapter->HeapReserveNodeScans,
        (LONG64)(After->node_scans - Before->node_scans));
    (VOID)InterlockedExchangeAdd64(
        &Adapter->HeapReserveGapScans,
        (LONG64)(After->gap_scans - Before->gap_scans));
    (VOID)InterlockedExchangeAdd64(
        &Adapter->HeapReserveFreeSlotScans,
        (LONG64)(After->free_slot_scans - Before->free_slot_scans));
}

static NTSTATUS AgxwQueueSubmitGlobalPrepareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _Inout_ PAGXW_SUBMIT_BACKING Backing)
{
    struct agxw_queue_heap_scan_census scan_before;
    struct agxw_queue_heap_scan_census scan_after;
    LARGE_INTEGER perf_start;
    BOOLEAN reserve_measuring = FALSE;
    uint32_t index;
    NTSTATUS status;

    perf_start = AgxwPerfCounterStart(Adapter);
    status = AgxwQueueHeapEnsureNodeCapacityLocked(Adapter, Memory);
    AgxwSubmitBackingPerfStop(
        Adapter, AGXW_SUBMIT_BACKING_PERF_CAPACITY, perf_start);
    if (!NT_SUCCESS(status))
        goto done;
    reserve_measuring = AgxwDiagnosticsCountersEnabled(Adapter);
    if (reserve_measuring) {
        AgxwQueueHeapScanCensusRead(
            Adapter->HeapSetState->heaps, NTASI_AGX_HEAP_CLASS_COUNT,
            &scan_before);
    }
    perf_start = AgxwPerfCounterStart(Adapter);
    if (ntasi_agx_heap_transaction_begin(
            Adapter->HeapSetState, &Backing->GlobalTransaction) !=
        NTASI_AGX_HEAP_SET_OK) {
        status = STATUS_INVALID_DEVICE_STATE;
        AgxwSubmitBackingPerfStop(
            Adapter, AGXW_SUBMIT_BACKING_PERF_GLOBAL_RESERVE,
            perf_start);
        if (reserve_measuring) {
            AgxwQueueHeapScanCensusRead(
                Adapter->HeapSetState->heaps, NTASI_AGX_HEAP_CLASS_COUNT,
                &scan_after);
            AgxwQueueHeapScanCensusRecord(
                Adapter, &scan_before, &scan_after);
        }
        reserve_measuring = FALSE;
        goto done;
    }
    Backing->GlobalOpen = TRUE;
    for (index = 0u; index < Memory->global_count; index++) {
        const struct ntasi_agx_submission_global_spec *spec =
            &Memory->global[index];
        struct ntasi_agx_heap_transaction_allocation ignored;

        if (spec->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
            spec->lifetime != NTASI_AGX_MEMORY_LIFETIME_SUBMISSION ||
            ntasi_agx_heap_transaction_reserve(
                Adapter->HeapSetState, &Backing->GlobalTransaction,
                (enum ntasi_agx_heap_class)spec->heap_class, spec->role,
                spec->size, spec->alignment, &ignored) !=
                NTASI_AGX_HEAP_SET_OK) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto rollback;
        }
    }
    AgxwSubmitBackingPerfStop(
        Adapter, AGXW_SUBMIT_BACKING_PERF_GLOBAL_RESERVE, perf_start);
    if (reserve_measuring) {
        AgxwQueueHeapScanCensusRead(
            Adapter->HeapSetState->heaps, NTASI_AGX_HEAP_CLASS_COUNT,
            &scan_after);
        AgxwQueueHeapScanCensusRecord(
            Adapter, &scan_before, &scan_after);
    }
    reserve_measuring = FALSE;
    perf_start = AgxwPerfCounterStart(Adapter);
    status = AgxwQueueProvisionNewBlocksLocked(
        Adapter, &Backing->GlobalTransaction);
    AgxwSubmitBackingPerfStop(
        Adapter, AGXW_SUBMIT_BACKING_PERF_PROVISION, perf_start);
    if (!NT_SUCCESS(status)) {
        if (Backing->GlobalTransaction.state != NTASI_AGX_HEAP_TX_OPEN)
            Backing->GlobalOpen = FALSE;
        return status;
    }
    perf_start = AgxwPerfCounterStart(Adapter);
    for (index = 0u; index < Memory->global_count; index++) {
        const struct ntasi_agx_submission_global_spec *spec =
            &Memory->global[index];
        struct agxw_queue_object_view view;
        struct ntasi_agx_submission_binding *binding =
            &Backing->GlobalBindings[index];

        status = AgxwQueueAllocationViewLocked(
            Adapter, &Backing->GlobalTransaction.allocations[index],
            AGXW_QUEUE_NO_PIPE, &view);
        if (!NT_SUCCESS(status)) {
            AgxwSubmitBackingPerfStop(
                Adapter, AGXW_SUBMIT_BACKING_PERF_BINDING_BUILD,
                perf_start);
            return status;
        }
        RtlZeroMemory(binding, sizeof(*binding));
        binding->dva = view.dva;
        binding->reserved_size =
            Backing->GlobalTransaction.allocations[index]
                .allocation.real_size;
        binding->size = spec->size;
        binding->cpu_address = (uintptr_t)view.cpu;
        binding->role = spec->role;
        binding->command_index = spec->command_index;
        binding->memory_class = spec->heap_class;
        binding->lifetime = spec->lifetime;
    }
    AgxwSubmitBackingPerfStop(
        Adapter, AGXW_SUBMIT_BACKING_PERF_BINDING_BUILD, perf_start);
    Backing->GlobalCount = Memory->global_count;
    status = STATUS_SUCCESS;
    goto done;

rollback:
    if (reserve_measuring) {
        AgxwSubmitBackingPerfStop(
            Adapter, AGXW_SUBMIT_BACKING_PERF_GLOBAL_RESERVE,
            perf_start);
        AgxwQueueHeapScanCensusRead(
            Adapter->HeapSetState->heaps, NTASI_AGX_HEAP_CLASS_COUNT,
            &scan_after);
        AgxwQueueHeapScanCensusRecord(Adapter, &scan_before, &scan_after);
    }
    if (ntasi_agx_heap_transaction_rollback(
            Adapter->HeapSetState, &Backing->GlobalTransaction) !=
        NTASI_AGX_HEAP_SET_OK) {
        AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 49);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Backing->GlobalOpen = FALSE;
done:
    return status;
}

static NTSTATUS AgxwQueueSubmitVmPrepareLocked(
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _Inout_ PAGXW_SUBMIT_BACKING Backing)
{
    PAGXW_ADAPTER adapter;
    struct agxw_queue_heap_scan_census scan_before;
    struct agxw_queue_heap_scan_census scan_after;
    LARGE_INTEGER perf_start;
    BOOLEAN reserve_measuring = FALSE;
    uint32_t index;
    uint32_t selected = 0u;
    NTSTATUS status;

    adapter = Backing->VmRuntime->Adapter;
    reserve_measuring = AgxwDiagnosticsCountersEnabled(adapter);
    if (reserve_measuring) {
        AgxwQueueHeapScanCensusRead(
            Backing->VmRuntime->Set.heaps,
            NTASI_AGX_VM_HEAP_CLASS_COUNT, &scan_before);
    }
    perf_start = AgxwPerfCounterStart(adapter);

    status = AgxwQueueVmHeapStatus(ntasi_agx_vm_heap_transaction_begin(
        &Backing->VmRuntime->Set, &Backing->VmTransaction));
    if (!NT_SUCCESS(status)) {
        AgxwSubmitBackingPerfStop(
            adapter, AGXW_SUBMIT_BACKING_PERF_VM_RESERVE, perf_start);
        if (reserve_measuring) {
            AgxwQueueHeapScanCensusRead(
                Backing->VmRuntime->Set.heaps,
                NTASI_AGX_VM_HEAP_CLASS_COUNT, &scan_after);
            AgxwQueueHeapScanCensusRecord(
                adapter, &scan_before, &scan_after);
        }
        return status;
    }
    Backing->VmOpen = TRUE;
    for (index = 0u; index < Memory->vm_count; index++) {
        const struct ntasi_agx_submission_vm_spec *spec = &Memory->vm[index];
        struct ntasi_agx_vm_heap_transaction_allocation ignored;
        enum ntasi_agx_vm_heap_class heap_class;

        if (spec->lifetime == NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER)
            continue;
        if (spec->lifetime != NTASI_AGX_MEMORY_LIFETIME_SUBMISSION ||
            spec->memory_class > NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW) {
            AgxwSubmitBackingPerfStop(
                adapter, AGXW_SUBMIT_BACKING_PERF_VM_RESERVE,
                perf_start);
            if (reserve_measuring) {
                AgxwQueueHeapScanCensusRead(
                    Backing->VmRuntime->Set.heaps,
                    NTASI_AGX_VM_HEAP_CLASS_COUNT, &scan_after);
                AgxwQueueHeapScanCensusRecord(
                    adapter, &scan_before, &scan_after);
            }
            reserve_measuring = FALSE;
            return STATUS_NOT_SUPPORTED;
        }
        heap_class = spec->memory_class ==
                             NTASI_AGX_VM_MEMORY_GPU_SHARED_RW ?
                         NTASI_AGX_VM_HEAP_GPU_SHARED :
                         NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE;
        status = AgxwQueueVmHeapStatus(
            ntasi_agx_vm_heap_transaction_reserve(
                &Backing->VmRuntime->Set, &Backing->VmTransaction,
                heap_class, spec->role, spec->size, spec->alignment,
                &ignored));
        if (!NT_SUCCESS(status))
            goto rollback;
        Backing->VmBindings[selected].plan_index = (uint16_t)index;
        selected++;
    }
    if (selected == 0u) {
        status = STATUS_INVALID_PARAMETER;
        goto rollback;
    }
    AgxwSubmitBackingPerfStop(
        adapter, AGXW_SUBMIT_BACKING_PERF_VM_RESERVE, perf_start);
    if (reserve_measuring) {
        AgxwQueueHeapScanCensusRead(
            Backing->VmRuntime->Set.heaps,
            NTASI_AGX_VM_HEAP_CLASS_COUNT, &scan_after);
        AgxwQueueHeapScanCensusRecord(
            adapter, &scan_before, &scan_after);
        reserve_measuring = FALSE;
    }
    perf_start = AgxwPerfCounterStart(adapter);
    status = AgxwQueueVmHeapProvisionLocked(
        Backing->VmRuntime, &Backing->VmTransaction);
    AgxwSubmitBackingPerfStop(
        adapter, AGXW_SUBMIT_BACKING_PERF_PROVISION, perf_start);
    if (!NT_SUCCESS(status)) {
        if (Backing->VmTransaction.state != NTASI_AGX_VM_HEAP_TX_OPEN)
            Backing->VmOpen = FALSE;
        return status;
    }
    perf_start = AgxwPerfCounterStart(adapter);
    for (index = 0u; index < selected; index++) {
        const struct ntasi_agx_vm_heap_transaction_allocation *allocation =
            &Backing->VmTransaction.allocations[index];
        struct ntasi_agx_submission_indexed_binding *indexed =
            &Backing->VmBindings[index];
        const struct ntasi_agx_submission_vm_spec *spec =
            &Memory->vm[indexed->plan_index];
        PVOID cpu;

        status = AgxwQueueVmHeapResolveLocked(
            Backing->VmRuntime, allocation, &cpu);
        if (!NT_SUCCESS(status)) {
            AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 50);
            AgxwSubmitBackingPerfStop(
                adapter, AGXW_SUBMIT_BACKING_PERF_BINDING_BUILD,
                perf_start);
            return status;
        }
        RtlZeroMemory(&indexed->binding, sizeof(indexed->binding));
        indexed->binding.dva = allocation->allocation.dva;
        indexed->binding.reserved_size = allocation->allocation.real_size;
        indexed->binding.size = spec->size;
        indexed->binding.cpu_address = (uintptr_t)cpu;
        indexed->binding.role = spec->role;
        indexed->binding.command_index = spec->command_index;
        indexed->binding.memory_class = spec->memory_class;
        indexed->binding.lifetime = spec->lifetime;
    }
    AgxwSubmitBackingPerfStop(
        adapter, AGXW_SUBMIT_BACKING_PERF_BINDING_BUILD, perf_start);
    Backing->VmCount = selected;
    return STATUS_SUCCESS;

rollback:
    AgxwSubmitBackingPerfStop(
        adapter, AGXW_SUBMIT_BACKING_PERF_VM_RESERVE, perf_start);
    if (reserve_measuring) {
        AgxwQueueHeapScanCensusRead(
            Backing->VmRuntime->Set.heaps,
            NTASI_AGX_VM_HEAP_CLASS_COUNT, &scan_after);
        AgxwQueueHeapScanCensusRecord(
            adapter, &scan_before, &scan_after);
    }
    if (ntasi_agx_vm_heap_transaction_rollback(
            &Backing->VmRuntime->Set, &Backing->VmTransaction) !=
        NTASI_AGX_VM_HEAP_OK) {
        AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 51);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Backing->VmOpen = FALSE;
    return status;
}

static NTSTATUS AgxwQueueSubmitTpcPrepareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _In_ const struct agxw_submit_transaction *Transaction,
    _Inout_ PAGXW_SUBMIT_BACKING Backing)
{
    const struct ntasi_agx_submission_vm_spec *tpc_spec = NULL;
    struct ntasi_agx_vm_heap_transaction_allocation selected;
    struct ntasi_agx_vm_heap_transaction_allocation reserved;
    const struct ntasi_agx_vm_heap_transaction_allocation *new_allocation = NULL;
    uint64_t current_size;
    uint32_t index;
    PVOID cpu = NULL;
    NTSTATUS status;

    if (Adapter == NULL || View == NULL || Memory == NULL ||
        Transaction == NULL || Backing == NULL || Backing->VmRuntime == NULL ||
        Transaction->state != AGXW_SUBMIT_TRANSACTION_RESERVED ||
        Transaction->reservation.token == 0u)
        return STATUS_INVALID_PARAMETER;

    for (index = 0u; index < Memory->vm_count; index++) {
        const struct ntasi_agx_submission_vm_spec *spec = &Memory->vm[index];

        if (spec->lifetime != NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER)
            continue;
        if (tpc_spec != NULL || spec->role != NTASI_AGX_MEMORY_TPC ||
            spec->memory_class != NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW ||
            spec->size != Memory->final_tpc_size || spec->size == 0u)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        tpc_spec = spec;
    }
    if (Memory->final_tpc_size == 0u)
        return tpc_spec == NULL ? STATUS_SUCCESS :
                                  STATUS_DEVICE_CONFIGURATION_ERROR;

    current_size = AgxwQueueTpcCurrentSizeLocked(
        Adapter, View->ContextId, View->QueueGeneration);
    if (current_size == 0u || Memory->final_tpc_size > current_size) {
        if (tpc_spec == NULL)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        status = AgxwQueueVmHeapStatus(
            ntasi_agx_vm_heap_transaction_begin(
                &Backing->VmRuntime->Set, &Backing->TpcVmTransaction));
        if (!NT_SUCCESS(status))
            return status;
        Backing->TpcVmOpen = TRUE;
        RtlZeroMemory(&reserved, sizeof(reserved));
        status = AgxwQueueVmHeapStatus(
            ntasi_agx_vm_heap_transaction_reserve(
                &Backing->VmRuntime->Set, &Backing->TpcVmTransaction,
                NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE, tpc_spec->role,
                tpc_spec->size, tpc_spec->alignment, &reserved));
        if (!NT_SUCCESS(status))
            goto fail;
        status = AgxwQueueVmHeapProvisionLocked(
            Backing->VmRuntime, &Backing->TpcVmTransaction);
        if (!NT_SUCCESS(status))
            goto fail;
        if (Backing->TpcVmTransaction.allocation_count != 1u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
        new_allocation = &Backing->TpcVmTransaction.allocations[0];
    } else if (tpc_spec != NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    RtlZeroMemory(&selected, sizeof(selected));
    status = AgxwQueueTpcPrepareLocked(
        Adapter, View->ContextId, View->QueueGeneration,
        Transaction->reservation.token, Memory->final_tpc_size,
        new_allocation, &selected);
    if (!NT_SUCCESS(status))
        goto fail;
    Backing->TpcPrepared = TRUE;
    if (new_allocation != NULL &&
        (selected.allocation.token.slot !=
             new_allocation->allocation.token.slot ||
         selected.allocation.token.reserved !=
             new_allocation->allocation.token.reserved ||
         selected.allocation.token.generation !=
             new_allocation->allocation.token.generation ||
         selected.allocation.dva != new_allocation->allocation.dva ||
         selected.allocation.real_size !=
             new_allocation->allocation.real_size)) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    status = AgxwQueueVmHeapResolveLocked(
        Backing->VmRuntime, &selected, &cpu);
    if (!NT_SUCCESS(status))
        goto fail;
    if (new_allocation != NULL)
        RtlZeroMemory(cpu, (SIZE_T)selected.allocation.real_size);

    RtlZeroMemory(&Backing->TpcBinding, sizeof(Backing->TpcBinding));
    Backing->TpcBinding.dva = selected.allocation.dva;
    Backing->TpcBinding.reserved_size = selected.allocation.real_size;
    Backing->TpcBinding.size = Memory->final_tpc_size;
    Backing->TpcBinding.cpu_address = (uintptr_t)cpu;
    Backing->TpcBinding.role = NTASI_AGX_MEMORY_TPC;
    Backing->TpcBinding.command_index = UINT16_MAX;
    Backing->TpcBinding.memory_class =
        NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW;
    Backing->TpcBinding.lifetime =
        NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER;
    return STATUS_SUCCESS;

fail:
    /*
     * Rolling this back matters far more than the failure that got us here.
     * An incomplete rollback poisons the queue backend, which makes
     * AgxwQueueCompletionStampViewLocked refuse every completion drain, which
     * the drain retries 256 times and converts into FIRMWARE_DOWN -- after
     * which every CreateAllocation fails and no D3D device can be created.
     * One recoverable TPC allocation failure thus killed the whole adapter.
     *
     * The three ways rollback can fail are recorded as distinct poison sites
     * so the cause is named rather than inferred; they arrive in the drain's
     * refusal status (see AGXW_STATUS_QUEUE_BACKEND_BASE).
     */
    if (Backing->TpcPrepared) {
        NTSTATUS abort_status = AgxwQueueTpcAbortLocked(
            Adapter, View->ContextId, View->QueueGeneration,
            Transaction->reservation.token);

        if (NT_SUCCESS(abort_status)) {
            Backing->TpcPrepared = FALSE;
        } else {
            (void)InterlockedCompareExchange(
                &Adapter->QueueTpcRollbackStatus, (LONG)abort_status, 0);
        }
    }
    if (Backing->TpcVmOpen) {
        if (Backing->TpcVmTransaction.state == NTASI_AGX_VM_HEAP_TX_OPEN) {
            int abort_result = ntasi_agx_vm_heap_transaction_abort(
                &Backing->VmRuntime->Set, &Backing->TpcVmTransaction);

            if (abort_result == NTASI_AGX_VM_HEAP_OK) {
                Backing->TpcVmOpen = FALSE;
            } else {
                (void)InterlockedCompareExchange(
                    &Adapter->QueueTpcRollbackVmResult,
                    (LONG)abort_result, 0);
                AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 70);
            }
        } else if (Backing->TpcVmTransaction.state ==
                   NTASI_AGX_VM_HEAP_TX_PUBLISHED) {
            /* Provision does not publish, so reaching here means a later stage
             * did.  A published transaction is retired, never aborted -- that
             * is the same contract the queue-destroy path already follows. */
            if (ntasi_agx_vm_heap_transaction_retire(
                    &Backing->VmRuntime->Set, &Backing->TpcVmTransaction) ==
                NTASI_AGX_VM_HEAP_OK)
                Backing->TpcVmOpen = FALSE;
            else
                AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 71);
        } else if (Backing->TpcVmTransaction.state ==
                       NTASI_AGX_VM_HEAP_TX_ROLLED_BACK ||
                   Backing->TpcVmTransaction.state ==
                       NTASI_AGX_VM_HEAP_TX_RETIRED) {
            /* Already unwound by the step that failed; nothing is leaked and
             * there is nothing to poison. */
            Backing->TpcVmOpen = FALSE;
        } else {
            AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 72);
        }
    }
    if (Backing->TpcPrepared || Backing->TpcVmOpen) {
        AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 52);
        AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 53);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    return status;
}

/* Called under DeviceLock. Sampling never waits for the timeout reader,
 * allocates memory, or touches the registry in the submission path. */
static VOID AgxwQueueSampleProgressLocked(PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state = Adapter->QueueBackendState;
    AGXW_PROGRESS_SAMPLE *sample;
    ULONGLONG now;

    if (state == NULL ||
        Adapter->Identity.gpu_generation != AGXW_T6000_GPU_GENERATION ||
        !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    now = KeQueryInterruptTime();
    if (now < state->NextProgress100ns ||
        InterlockedCompareExchange(&state->ProgressBusy, 1, 0) != 0)
        return;
    state->NextProgress100ns = now + 10ull * 10000000ull;
    sample = &state->Progress[state->ProgressIndex++ % RTL_NUMBER_OF(state->Progress)];
    sample->Time100ns = now;
    sample->Submissions = Adapter->SubmitPerfCalls;
    sample->SubmitTicks = Adapter->SubmitPerfTicks;
    sample->ReadRanges = Adapter->SubmitPerfReadSetRanges;
    sample->Completions = Adapter->SubmitToCompletionCount;
    sample->CompletionTicks = Adapter->SubmitToCompletionTicks;
    sample->Flips = Adapter->DisplayFlipCompletedGeneration;
    sample->VsyncCallbacks = Adapter->DisplayVsyncCallbackCount;
    sample->Allocations = Adapter->AllocationCount;
    sample->LiveVms = Adapter->VmTable.live_count;
    (void)InterlockedExchange(&state->ProgressBusy, 0);
}

_Use_decl_annotations_
VOID AgxwQueuePersistProgress(PAGXW_ADAPTER Adapter)
{
    PAGXW_QUEUE_BACKEND_STATE state = Adapter->QueueBackendState;
    UNICODE_STRING name;
    HANDLE key;
    PVOID snapshot;

    if (state == NULL || Adapter->PhysicalDeviceObject == NULL ||
        Adapter->Identity.gpu_generation != AGXW_T6000_GPU_GENERATION ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    RtlInitUnicodeString(&name, L"AgxwProgressV1");
    snapshot = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(state->Progress),
                               AGXW_QUEUE_STATE_TAG);
    if (snapshot == NULL)
        return;
    if (InterlockedCompareExchange(&state->ProgressBusy, 1, 0) == 0) {
        RtlCopyMemory(snapshot, state->Progress, sizeof(state->Progress));
        (void)InterlockedExchange(&state->ProgressBusy, 0);
        /* The following paging diagnostics write flushes this same key. */
        if (NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
                PLUGPLAY_REGKEY_DRIVER, KEY_SET_VALUE, &key))) {
            (void)ZwSetValueKey(key, &name, 0, REG_BINARY, snapshot,
                                (ULONG)sizeof(state->Progress));
            ZwClose(key);
        }
    }
    ExFreePoolWithTag(snapshot, AGXW_QUEUE_STATE_TAG);
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingPrepareLocked(
    PAGXW_ADAPTER Adapter, PAGXW_DEVICE Device,
    const AGXW_SUBMIT_CONTEXT_VIEW *View,
    const struct ntasi_agx_submission_memory_plan *Memory,
    const struct agxw_submit_transaction *Transaction,
    const uint32_t SceneSlot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    uint64_t SceneMask, uint64_t RebindMask,
    PAGXW_SUBMIT_BACKING *Backing)
{
    PAGXW_SUBMIT_BACKING backing;
    PAGXW_QUEUE_VM_HEAP_RUNTIME vm_runtime;
    struct agxw_queue_heap_scan_census tpc_scan_before;
    struct agxw_queue_heap_scan_census tpc_scan_after;
    LARGE_INTEGER perf_start;
    BOOLEAN measure;
    NTSTATUS status;

    if (Backing != NULL)
        *Backing = NULL;
    if (Adapter == NULL || Device == NULL || View == NULL || Memory == NULL ||
        Transaction == NULL || SceneSlot == NULL ||
        Backing == NULL || Memory->command_count == 0u ||
        Memory->command_count > NTASI_AGX_SUBMIT_MAX_HW_COMMANDS ||
        Memory->global_count == 0u ||
        Memory->global_count > NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS ||
        Memory->vm_count == 0u ||
        Memory->vm_count > NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS ||
        Transaction->state != AGXW_SUBMIT_TRANSACTION_RESERVED ||
        Transaction->reservation.token == 0u || View->ContextId == 0u ||
        View->QueueGeneration == 0u ||
        (RebindMask & ~SceneMask) != 0u ||
        (Memory->command_count < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS &&
         (SceneMask >> Memory->command_count) != 0u) ||
        ((Memory->final_tpc_size == 0u) != (SceneMask == 0u)) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    AgxwQueueSampleProgressLocked(Adapter);
    status = AgxwQueueVmHeapEnsureLocked(
        Adapter, Device, &vm_runtime, NULL);
    if (!NT_SUCCESS(status))
        return status;
    perf_start = AgxwPerfCounterStart(Adapter);
    backing = (PAGXW_SUBMIT_BACKING)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*backing), AGXW_QUEUE_SUBMIT_TAG);
    AgxwSubmitBackingPerfStop(
        Adapter, AGXW_SUBMIT_BACKING_PERF_ALLOCATION, perf_start);
    if (backing == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    /* ExAllocatePool2 zero-initializes unless POOL_FLAG_UNINITIALIZED is
     * requested. Keep that allocator guarantee because the transaction
     * ownership flags below intentionally begin clear; another whole-object
     * write here only doubles initialization of this large hot-path record. */
    backing->Device = Device;
    backing->VmRuntime = vm_runtime;
    backing->QueueId = View->ContextId;
    backing->QueueGeneration = View->QueueGeneration;
    backing->SubmissionToken = Transaction->reservation.token;
    backing->SceneMask = SceneMask;
    backing->RebindMask = RebindMask;
    {
        uint32_t index;

        for (index = 0u; index < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; index++) {
            backing->SceneSlot[index] = SceneSlot[index];
            if ((SceneMask & (UINT64_C(1) << index)) == 0u)
                backing->SceneSlot[index] = UINT32_MAX;
        }
    }

    status = AgxwQueueSubmitGlobalPrepareLocked(Adapter, Memory, backing);
    if (!NT_SUCCESS(status))
        goto fail;
    status = AgxwQueueSubmitVmPrepareLocked(Memory, backing);
    if (!NT_SUCCESS(status))
        goto fail;
    measure = AgxwDiagnosticsCountersEnabled(Adapter);
    if (measure) {
        AgxwQueueHeapScanCensusRead(
            vm_runtime->Set.heaps, NTASI_AGX_VM_HEAP_CLASS_COUNT,
            &tpc_scan_before);
    }
    perf_start = AgxwPerfCounterStart(Adapter);
    status = AgxwQueueSubmitTpcPrepareLocked(
        Adapter, View, Memory, Transaction, backing);
    AgxwSubmitBackingPerfStop(
        Adapter, AGXW_SUBMIT_BACKING_PERF_TPC, perf_start);
    if (measure) {
        AgxwQueueHeapScanCensusRead(
            vm_runtime->Set.heaps, NTASI_AGX_VM_HEAP_CLASS_COUNT,
            &tpc_scan_after);
        AgxwQueueHeapScanCensusRecord(
            Adapter, &tpc_scan_before, &tpc_scan_after);
    }
    if (!NT_SUCCESS(status))
        goto fail;
    perf_start = AgxwPerfCounterStart(Adapter);
    if (ntasi_agx_submission_binding_set_build(
            Memory, backing->GlobalBindings, backing->GlobalCount,
            backing->VmBindings, backing->VmCount,
            Memory->final_tpc_size != 0u ? &backing->TpcBinding : NULL,
            &backing->Bindings) != NTASI_AGX_SUBMISSION_BINDINGS_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        AgxwSubmitBackingPerfStop(
            Adapter, AGXW_SUBMIT_BACKING_PERF_BINDING_BUILD,
            perf_start);
        goto fail;
    }
    AgxwSubmitBackingPerfStop(
        Adapter, AGXW_SUBMIT_BACKING_PERF_BINDING_BUILD, perf_start);
    *Backing = backing;
    return STATUS_SUCCESS;

fail:
    if (backing->TpcPrepared &&
        NT_SUCCESS(AgxwQueueTpcAbortLocked(
            Adapter, View->ContextId, View->QueueGeneration,
            Transaction->reservation.token)))
        backing->TpcPrepared = FALSE;
    if (backing->TpcVmOpen &&
        backing->TpcVmTransaction.state == NTASI_AGX_VM_HEAP_TX_OPEN &&
        ntasi_agx_vm_heap_transaction_abort(
            &vm_runtime->Set, &backing->TpcVmTransaction) ==
            NTASI_AGX_VM_HEAP_OK)
        backing->TpcVmOpen = FALSE;
    if (backing->VmOpen &&
        ntasi_agx_vm_heap_transaction_abort(
            &vm_runtime->Set, &backing->VmTransaction) ==
            NTASI_AGX_VM_HEAP_OK)
        backing->VmOpen = FALSE;
    if (backing->GlobalOpen &&
        ntasi_agx_heap_transaction_abort(
            Adapter->HeapSetState, &backing->GlobalTransaction) ==
            NTASI_AGX_HEAP_SET_OK)
        backing->GlobalOpen = FALSE;
    if (backing->TpcPrepared || backing->TpcVmOpen ||
        backing->VmOpen || backing->GlobalOpen) {
        AGXW_QUEUE_NOTE_POISON(vm_runtime, 54);
        AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 55);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    ExFreePoolWithTag(backing, AGXW_QUEUE_SUBMIT_TAG);
    return status;
}

_Use_decl_annotations_
const struct ntasi_agx_submission_binding_set *
AgxwQueueSubmitBackingBindingsLocked(const AGXW_SUBMIT_BACKING *Backing)
{
    if (Backing == NULL || !Backing->GlobalOpen || !Backing->VmOpen ||
        Backing->GlobalPublished || Backing->VmPublished ||
        (Backing->SceneMask != 0u && !Backing->TpcPrepared))
        return NULL;
    return &Backing->Bindings;
}

static uint32_t AgxwQueueWritebackHash(uint64_t PhysicalAddress)
{
    uint64_t page = PhysicalAddress / NTASI_AGX_BO_UAT_PAGE_SIZE;

    return (uint32_t)(page * UINT64_C(11400714819323198485));
}

static PAGXW_SUBMISSION_SHADOW_REFERENCE
AgxwQueueSubmitWritebackFindLocked(
    PAGXW_SUBMIT_BACKING Backing, uint64_t PhysicalAddress)
{
    uint32_t slot;

    if (Backing == NULL || Backing->WritebackReferences == NULL ||
        Backing->WritebackCapacity == 0u)
        return NULL;
    slot = AgxwQueueWritebackHash(PhysicalAddress) &
           (Backing->WritebackCapacity - 1u);
    while (Backing->WritebackReferences[slot].Allocation != NULL) {
        PAGXW_SUBMISSION_SHADOW_REFERENCE reference =
            &Backing->WritebackReferences[slot];

        if (reference->PhysicalAddress == PhysicalAddress)
            return reference;
        slot = (slot + 1u) & (Backing->WritebackCapacity - 1u);
    }
    return NULL;
}

static NTSTATUS AgxwQueueSubmitWritebackGrowLocked(
    _Inout_ PAGXW_SUBMIT_BACKING Backing)
{
    PAGXW_SUBMISSION_SHADOW_REFERENCE references;
    uint64_t *order;
    uint32_t old_capacity;
    uint32_t new_capacity;
    uint32_t index;

    if (Backing == NULL)
        return STATUS_INVALID_PARAMETER;
    old_capacity = Backing->WritebackCapacity;
    if (old_capacity == 0u)
        new_capacity = 64u;
    else {
        if (old_capacity > UINT32_MAX / 2u)
            return STATUS_INTEGER_OVERFLOW;
        new_capacity = old_capacity * 2u;
    }
    if ((SIZE_T)new_capacity > MAXSIZE_T / sizeof(*references) ||
        (SIZE_T)new_capacity > MAXSIZE_T / sizeof(*order))
        return STATUS_INTEGER_OVERFLOW;
    references = (PAGXW_SUBMISSION_SHADOW_REFERENCE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)new_capacity * sizeof(*references),
        AGXW_QUEUE_WRITEBACK_TAG);
    if (references == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    order = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)new_capacity * sizeof(*order),
        AGXW_QUEUE_WRITEBACK_TAG);
    if (order == NULL) {
        ExFreePoolWithTag(references, AGXW_QUEUE_WRITEBACK_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(
        references, (SIZE_T)new_capacity * sizeof(*references));
    RtlZeroMemory(order, (SIZE_T)new_capacity * sizeof(*order));
    if (Backing->WritebackOrderPhysical != NULL &&
        Backing->WritebackCount != 0u) {
        RtlCopyMemory(
            order, Backing->WritebackOrderPhysical,
            (SIZE_T)Backing->WritebackCount * sizeof(*order));
    }
    for (index = 0u; index < old_capacity; index++) {
        AGXW_SUBMISSION_SHADOW_REFERENCE current;
        uint32_t slot;

        if (Backing->WritebackReferences[index].Allocation == NULL)
            continue;
        current = Backing->WritebackReferences[index];
        slot = AgxwQueueWritebackHash(current.PhysicalAddress) &
               (new_capacity - 1u);
        while (references[slot].Allocation != NULL)
            slot = (slot + 1u) & (new_capacity - 1u);
        references[slot] = current;
    }
    if (Backing->WritebackReferences != NULL) {
        RtlZeroMemory(
            Backing->WritebackReferences,
            (SIZE_T)old_capacity * sizeof(*references));
        ExFreePoolWithTag(
            Backing->WritebackReferences, AGXW_QUEUE_WRITEBACK_TAG);
    }
    if (Backing->WritebackOrderPhysical != NULL) {
        RtlZeroMemory(
            Backing->WritebackOrderPhysical,
            (SIZE_T)old_capacity * sizeof(*order));
        ExFreePoolWithTag(
            Backing->WritebackOrderPhysical, AGXW_QUEUE_WRITEBACK_TAG);
    }
    Backing->WritebackReferences = references;
    Backing->WritebackOrderPhysical = order;
    Backing->WritebackCapacity = new_capacity;
    return STATUS_SUCCESS;
}

static VOID AgxwQueueSubmitWritebackReleaseLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing)
{
    uint32_t index;

    if (Adapter == NULL || Backing == NULL)
        return;
    for (index = 0u; index < Backing->PrimaryWriteCount; index++) {
        if (Backing->PrimaryWriteAllocations[index] != NULL) {
            AgxwReleasePrimaryWriteAllocationLocked(
                Adapter, Backing->PrimaryWriteAllocations[index], FALSE);
            Backing->PrimaryWriteAllocations[index] = NULL;
        }
    }
    Backing->PrimaryWriteCount = 0u;
    for (index = 0u; index < Backing->PrimaryReadCount; index++) {
        if (Backing->PrimaryReadAllocations[index] != NULL) {
            AgxwReleasePrimaryReadAllocationLocked(
                Adapter, Backing->PrimaryReadAllocations[index]);
            Backing->PrimaryReadAllocations[index] = NULL;
        }
    }
    Backing->PrimaryReadCount = 0u;
    if (Backing->WritebackGateOwned) {
        Backing->WritebackGateOwned = FALSE;
        AgxwReleaseAllocationShadowSubmission(Adapter);
    }
    for (index = 0u; index < Backing->WritebackCapacity; index++) {
        if (Backing->WritebackReferences[index].Allocation == NULL)
            continue;
        if (Backing->WritebackReferences[index].Finalized == 0u) {
            AgxwDereferenceAllocationShadowForSubmissionLocked(
                Adapter, &Backing->WritebackReferences[index]);
        }
    }
    if (Backing->WritebackReferences != NULL) {
        RtlZeroMemory(
            Backing->WritebackReferences,
            (SIZE_T)Backing->WritebackCapacity *
                sizeof(*Backing->WritebackReferences));
        ExFreePoolWithTag(
            Backing->WritebackReferences, AGXW_QUEUE_WRITEBACK_TAG);
    }
    if (Backing->WritebackOrderPhysical != NULL) {
        RtlZeroMemory(
            Backing->WritebackOrderPhysical,
            (SIZE_T)Backing->WritebackCapacity *
                sizeof(*Backing->WritebackOrderPhysical));
        ExFreePoolWithTag(
            Backing->WritebackOrderPhysical, AGXW_QUEUE_WRITEBACK_TAG);
    }
    Backing->WritebackReferences = NULL;
    Backing->WritebackOrderPhysical = NULL;
    Backing->WritebackCount = 0u;
    Backing->WritebackCapacity = 0u;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingRetainWritebackPhysicalLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing,
    uint64_t PhysicalAddress)
{
    return AgxwQueueSubmitBackingRetainWritebackPhysicalCachedLocked(
        Adapter, Backing, PhysicalAddress, NULL, NULL, NULL);
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingRetainPrimaryWritePhysicalExLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMIT_BACKING Backing,
    uint64_t PhysicalAddress,
    BOOLEAN *IsCanonicalDirectScanoutOut,
    PAGXW_ALLOCATION *AllocationOut,
    SIZE_T *PageIndexOut)
{
    PAGXW_ALLOCATION allocation = NULL;
    BOOLEAN is_canonical = FALSE;
    SIZE_T page_index = 0u;
    NTSTATUS status;
    uint32_t index;

    if (IsCanonicalDirectScanoutOut != NULL)
        *IsCanonicalDirectScanoutOut = FALSE;
    if (AllocationOut != NULL)
        *AllocationOut = NULL;
    if (PageIndexOut != NULL)
        *PageIndexOut = 0u;
    if (Adapter == NULL || Backing == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwRetainPrimaryWriteAllocationByPhysicalExLocked(
        Adapter, PhysicalAddress, &allocation, &is_canonical, &page_index);
    if (status == STATUS_NOT_FOUND)
        return STATUS_SUCCESS;
    if (!NT_SUCCESS(status))
        return status;
    if (allocation == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (IsCanonicalDirectScanoutOut != NULL)
        *IsCanonicalDirectScanoutOut = is_canonical;
    if (AllocationOut != NULL)
        *AllocationOut = allocation;
    if (PageIndexOut != NULL)
        *PageIndexOut = page_index;
    for (index = 0u; index < Backing->PrimaryWriteCount; index++) {
        if (Backing->PrimaryWriteAllocations[index] == allocation) {
            AgxwReleasePrimaryWriteAllocationLocked(Adapter, allocation, FALSE);
            return STATUS_SUCCESS;
        }
    }
    if (Backing->PrimaryWriteCount >= ARRAYSIZE(Backing->PrimaryWriteAllocations)) {
        AgxwReleasePrimaryWriteAllocationLocked(Adapter, allocation, FALSE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Backing->PrimaryWriteAllocations[Backing->PrimaryWriteCount++] = allocation;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingRetainPrimaryWritePhysicalLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMIT_BACKING Backing,
    uint64_t PhysicalAddress)
{
    return AgxwQueueSubmitBackingRetainPrimaryWritePhysicalExLocked(
        Adapter, Backing, PhysicalAddress, NULL, NULL, NULL);
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingRetainPrimaryReadPhysicalLocked(
    PAGXW_ADAPTER Adapter,
    PAGXW_SUBMIT_BACKING Backing,
    uint64_t PhysicalAddress)
{
    PAGXW_ALLOCATION allocation = NULL;
    NTSTATUS status;
    uint32_t index;

    if (Adapter == NULL || Backing == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwRetainPrimaryReadAllocationByPhysicalLocked(
        Adapter, PhysicalAddress, &allocation);
    if (status == STATUS_NOT_FOUND || allocation == NULL)
        return STATUS_SUCCESS;
    if (!NT_SUCCESS(status))
        return status;
    for (index = 0u; index < Backing->PrimaryReadCount; index++) {
        if (Backing->PrimaryReadAllocations[index] == allocation) {
            AgxwReleasePrimaryReadAllocationLocked(Adapter, allocation);
            return STATUS_SUCCESS;
        }
    }
    if (Backing->PrimaryReadCount >= ARRAYSIZE(Backing->PrimaryReadAllocations)) {
        AgxwReleasePrimaryReadAllocationLocked(Adapter, allocation);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Backing->PrimaryReadAllocations[Backing->PrimaryReadCount++] = allocation;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingRetainWritebackPhysicalCachedLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing,
    uint64_t PhysicalAddress,
    struct agxw_submit_resolution_cache *ResolutionCache,
    const struct agxw_submit_va_resolution *Resolution,
    const struct agxw_submit_resolution_token *Token)
{
    AGXW_SUBMISSION_SHADOW_REFERENCE reference;
    uint64_t physical;
    uint32_t slot;
    NTSTATUS status;

    if (Adapter == NULL || Backing == NULL ||
        !Backing->GlobalOpen || !Backing->VmOpen ||
        Backing->GlobalPublished || Backing->VmPublished ||
        Backing->Token != 0u || Backing->WritebackDirty ||
        Backing->WritebackFinalized)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    if (Backing->WritebackCapacity != 0u) {
        slot = AgxwQueueWritebackHash(physical) &
               (Backing->WritebackCapacity - 1u);
        while (Backing->WritebackReferences[slot].Allocation != NULL) {
            if (Backing->WritebackReferences[slot].PhysicalAddress ==
                physical)
                return STATUS_SUCCESS;
            slot = (slot + 1u) & (Backing->WritebackCapacity - 1u);
        }
    }
    RtlZeroMemory(&reference, sizeof(reference));
    status = AgxwReferenceAllocationShadowPhysicalForSubmissionCachedLocked(
        Adapter, physical, ResolutionCache, Resolution, Token, &reference);
    if (status == STATUS_NOT_FOUND)
        return STATUS_SUCCESS;
    if (!NT_SUCCESS(status))
        return status;
    if (Backing->WritebackCapacity == 0u ||
        Backing->WritebackCount + 1u >
            Backing->WritebackCapacity -
                Backing->WritebackCapacity / 4u) {
        status = AgxwQueueSubmitWritebackGrowLocked(Backing);
        if (!NT_SUCCESS(status)) {
            AgxwDereferenceAllocationShadowForSubmissionLocked(
                Adapter, &reference);
            return status;
        }
    }
    if (Backing->WritebackOrderPhysical == NULL ||
        Backing->WritebackCount >= Backing->WritebackCapacity) {
        AgxwDereferenceAllocationShadowForSubmissionLocked(
            Adapter, &reference);
        return STATUS_INVALID_DEVICE_STATE;
    }
    slot = AgxwQueueWritebackHash(reference.PhysicalAddress) &
           (Backing->WritebackCapacity - 1u);
    while (Backing->WritebackReferences[slot].Allocation != NULL)
        slot = (slot + 1u) & (Backing->WritebackCapacity - 1u);
    Backing->WritebackReferences[slot] = reference;
    Backing->WritebackOrderPhysical[Backing->WritebackCount] =
        reference.PhysicalAddress;
    Backing->WritebackCount++;
    if (AgxwDiagnosticsCountersEnabled(Adapter))
        (void)InterlockedIncrement64(&Adapter->SubmitPerfWriteRetainRefs);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
BOOLEAN AgxwQueueSubmitBackingHasWritebackLocked(
    const AGXW_SUBMIT_BACKING *Backing)
{
    return Backing != NULL && Backing->WritebackCount != 0u;
}

_Use_decl_annotations_
VOID AgxwQueueSubmitBackingSetFullscreenDiagnosticLocked(
    PAGXW_SUBMIT_BACKING Backing, uint32_t RenderSerial,
    uint64_t TargetPhysical)
{
    if (Backing == NULL || RenderSerial == 0u || TargetPhysical == 0u ||
        Backing->GlobalPublished || Backing->VmPublished ||
        Backing->Token != 0u)
        return;
    Backing->DiagFullscreenRenderSerial = RenderSerial;
    Backing->DiagFullscreenTargetPhysical = TargetPhysical;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingValidateWritebackLocked(
    PAGXW_ADAPTER Adapter, const AGXW_SUBMIT_BACKING *Backing)
{
    uint32_t index;

    if (Adapter == NULL || Backing == NULL ||
        Backing->GlobalPublished || Backing->VmPublished ||
        Backing->WritebackDirty || Backing->WritebackFinalized)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < Backing->WritebackCapacity; index++) {
        NTSTATUS status;

        if (Backing->WritebackReferences[index].Allocation == NULL)
            continue;
        status =
            AgxwValidateAllocationShadowReferenceForSubmissionLocked(
                Adapter, &Backing->WritebackReferences[index]);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingResetWritebackLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing)
{
    if (Adapter == NULL || Backing == NULL ||
        Backing->GlobalPublished || Backing->VmPublished ||
        Backing->WritebackDirty || Backing->WritebackFinalized ||
        Backing->WritebackGateOwned)
        return STATUS_INVALID_PARAMETER;
    AgxwQueueSubmitWritebackReleaseLocked(Adapter, Backing);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueSubmitReadGrowLocked(
    _Inout_ PAGXW_SUBMIT_BACKING Backing)
{
    PAGXW_SUBMISSION_SHADOW_REFERENCE references;
    uint32_t old_capacity;
    uint32_t new_capacity;
    uint32_t index;

    if (Backing == NULL)
        return STATUS_INVALID_PARAMETER;
    old_capacity = Backing->ReadCapacity;
    if (old_capacity == 0u)
        new_capacity = 64u;
    else {
        if (old_capacity > UINT32_MAX / 2u)
            return STATUS_INTEGER_OVERFLOW;
        new_capacity = old_capacity * 2u;
    }
    if ((SIZE_T)new_capacity > MAXSIZE_T / sizeof(*references))
        return STATUS_INTEGER_OVERFLOW;
    references = (PAGXW_SUBMISSION_SHADOW_REFERENCE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)new_capacity * sizeof(*references),
        AGXW_QUEUE_READSET_TAG);
    if (references == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(
        references, (SIZE_T)new_capacity * sizeof(*references));
    for (index = 0u; index < old_capacity; index++) {
        AGXW_SUBMISSION_SHADOW_REFERENCE current;
        uint32_t slot;

        if (Backing->ReadReferences[index].Allocation == NULL)
            continue;
        current = Backing->ReadReferences[index];
        slot = AgxwQueueWritebackHash(current.PhysicalAddress) &
               (new_capacity - 1u);
        while (references[slot].Allocation != NULL)
            slot = (slot + 1u) & (new_capacity - 1u);
        references[slot] = current;
    }
    if (Backing->ReadReferences != NULL) {
        RtlZeroMemory(
            Backing->ReadReferences,
            (SIZE_T)old_capacity * sizeof(*references));
        ExFreePoolWithTag(
            Backing->ReadReferences, AGXW_QUEUE_READSET_TAG);
    }
    Backing->ReadReferences = references;
    Backing->ReadCapacity = new_capacity;
    return STATUS_SUCCESS;
}

static VOID AgxwQueueSubmitReadReleaseLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing)
{
    LARGE_INTEGER perf_start;
    LARGE_INTEGER perf_end;
    BOOLEAN perf_measure;
    uint64_t released_refs;
    uint64_t scanned_slots;
    uint32_t index;

    if (Adapter == NULL || Backing == NULL)
        return;
    if (Backing->ReadCapacity == 0u && Backing->ReadCount == 0u &&
        Backing->ReadReferences == NULL && Backing->ReadSnapshot == NULL) {
        return;
    }
    perf_measure = AgxwDiagnosticsCountersEnabled(Adapter);
    perf_start.QuadPart = perf_measure ?
        KeQueryPerformanceCounter(NULL).QuadPart : 0;
    released_refs = Backing->ReadSnapshot != NULL
                        ? AgxwReadRetentionSnapshotAllocationCountLocked(
                              Backing->ReadSnapshot)
                        : Backing->ReadCount;
    scanned_slots = Backing->ReadCapacity;
    if (Backing->ReadSnapshot != NULL) {
        PAGXW_READ_RETENTION_SNAPSHOT snapshot = Backing->ReadSnapshot;
        NTSTATUS status;

        Backing->ReadSnapshot = NULL;
        status = AgxwReadRetentionSnapshotReleaseSubmissionLocked(
            Adapter, snapshot);
        if (!NT_SUCCESS(status)) {
            KeBugCheckEx(
                DRIVER_VERIFIER_DETECTED_VIOLATION,
                0x4157583eu, (ULONG_PTR)Adapter,
                (ULONG_PTR)snapshot, (ULONG_PTR)status);
        }
        AgxwReadRetentionSnapshotReleaseLocked(Adapter, snapshot);
    }
    for (index = 0u; index < Backing->ReadCapacity; index++) {
        if (Backing->ReadReferences[index].Allocation == NULL)
            continue;
        AgxwDereferenceAllocationShadowForSubmissionLocked(
            Adapter, &Backing->ReadReferences[index]);
    }
    if (Backing->ReadReferences != NULL) {
        RtlZeroMemory(
            Backing->ReadReferences,
            (SIZE_T)Backing->ReadCapacity *
                sizeof(*Backing->ReadReferences));
        ExFreePoolWithTag(
            Backing->ReadReferences, AGXW_QUEUE_READSET_TAG);
    }
    Backing->ReadReferences = NULL;
    Backing->ReadCount = 0u;
    Backing->ReadCapacity = 0u;
    if (perf_measure) {
        perf_end = KeQueryPerformanceCounter(NULL);
        AgxwPerfRecordQpcInterval(
            &Adapter->ReadRetentionReleaseCalls,
            &Adapter->ReadRetentionReleaseTicks,
            perf_start, perf_end);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->ReadRetentionReleaseRefs, (LONG64)released_refs);
        (VOID)InterlockedExchangeAdd64(
            &Adapter->ReadRetentionReleaseSlots, (LONG64)scanned_slots);
    }
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingRetainReadPhysicalLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing,
    uint64_t PhysicalAddress)
{
    AGXW_SUBMISSION_SHADOW_REFERENCE reference;
    uint64_t physical;
    uint32_t slot;
    NTSTATUS status;

    if (Adapter == NULL || Backing == NULL ||
        !Backing->GlobalOpen || !Backing->VmOpen ||
        Backing->GlobalPublished || Backing->VmPublished ||
        Backing->Token != 0u || Backing->ReadSnapshot != NULL)
        return STATUS_INVALID_PARAMETER;
    physical = PhysicalAddress &
               ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
    if (Backing->ReadCapacity != 0u) {
        slot = AgxwQueueWritebackHash(physical) &
               (Backing->ReadCapacity - 1u);
        while (Backing->ReadReferences[slot].Allocation != NULL) {
            if (Backing->ReadReferences[slot].PhysicalAddress == physical)
                return STATUS_SUCCESS;
            slot = (slot + 1u) & (Backing->ReadCapacity - 1u);
        }
    }
    RtlZeroMemory(&reference, sizeof(reference));
    status = AgxwReferenceAllocationShadowPhysicalForSubmissionLocked(
        Adapter, physical, &reference);
    if (status == STATUS_NOT_FOUND)
        return STATUS_SUCCESS;
    if (!NT_SUCCESS(status))
        return status;
    if (Backing->ReadCapacity == 0u ||
        Backing->ReadCount + 1u >
            Backing->ReadCapacity - Backing->ReadCapacity / 4u) {
        status = AgxwQueueSubmitReadGrowLocked(Backing);
        if (!NT_SUCCESS(status)) {
            AgxwDereferenceAllocationShadowForSubmissionLocked(
                Adapter, &reference);
            return status;
        }
    }
    slot = AgxwQueueWritebackHash(reference.PhysicalAddress) &
           (Backing->ReadCapacity - 1u);
    while (Backing->ReadReferences[slot].Allocation != NULL)
        slot = (slot + 1u) & (Backing->ReadCapacity - 1u);
    Backing->ReadReferences[slot] = reference;
    Backing->ReadCount++;
    if (AgxwDiagnosticsCountersEnabled(Adapter))
        (void)InterlockedIncrement64(&Adapter->SubmitPerfReadRetainRefs);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingAdoptReadSnapshotLocked(
    PAGXW_SUBMIT_BACKING Backing,
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot)
{
    if (Backing == NULL || Snapshot == NULL ||
        !Backing->GlobalOpen || !Backing->VmOpen ||
        Backing->GlobalPublished || Backing->VmPublished ||
        Backing->Token != 0u || Backing->ReadSnapshot != NULL ||
        Backing->ReadReferences != NULL || Backing->ReadCount != 0u ||
        Backing->ReadCapacity != 0u)
        return STATUS_INVALID_PARAMETER;
    Backing->ReadSnapshot = Snapshot;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingValidateReadsLocked(
    PAGXW_ADAPTER Adapter, const AGXW_SUBMIT_BACKING *Backing)
{
    uint32_t index;

    if (Adapter == NULL || Backing == NULL ||
        Backing->GlobalPublished || Backing->VmPublished)
        return STATUS_INVALID_PARAMETER;
    if (Backing->ReadSnapshot != NULL) {
        if (Backing->Device == NULL ||
            !AgxwUserUatReadRetentionSnapshotCurrentLocked(
                Backing->Device, Backing->ReadSnapshot)) {
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement64(
                    &Adapter->ReadRetentionCacheValidationRetries);
            }
            return STATUS_RETRY;
        }
        return AgxwReadRetentionSnapshotValidateLocked(
            Adapter, Backing->ReadSnapshot);
    }
    for (index = 0u; index < Backing->ReadCapacity; index++) {
        NTSTATUS status;

        if (Backing->ReadReferences[index].Allocation == NULL)
            continue;
        status = AgxwValidateAllocationShadowReferenceForSubmissionLocked(
            Adapter, &Backing->ReadReferences[index]);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingPreparePublicationLocked(
    PAGXW_ADAPTER Adapter, const AGXW_SUBMIT_BACKING *Backing,
    PAGXW_SUBMIT_PUBLICATION_VIEW View)
{
    uintptr_t vm_identity = 0u;
    uint64_t mapping_generation = 0u;
    uint64_t direct_binding_generation;
    uint64_t pfn_conflict_generation;
    NTSTATUS status;

    if (View != NULL)
        RtlZeroMemory(View, sizeof(*View));
    if (Adapter == NULL || Backing == NULL || View == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Backing->ReadSnapshot == NULL || Backing->Device == NULL ||
        Backing->Device->Adapter != Adapter)
        return STATUS_NOT_FOUND;
    status = AgxwUserUatSubmitEpochLocked(
        Backing->Device, &vm_identity, &mapping_generation);
    if (!NT_SUCCESS(status))
        return status;
    if (!AgxwReadRetentionSnapshotEpochMatchesLocked(
            Backing->ReadSnapshot, vm_identity, mapping_generation,
            Adapter->AllocationShadowLookupGeneration))
        return STATUS_RETRY;
    direct_binding_generation =
        AgxwDirectBindingMutationGenerationLocked(
            Adapter, Backing->Device->KmdProcess);
    pfn_conflict_generation =
        AgxwDirectBindingPfnConflictGenerationLocked(Adapter);
    if (!AgxwReadRetentionSnapshotPublicationEpochMatchesLocked(
            Backing->ReadSnapshot, vm_identity, mapping_generation,
            direct_binding_generation, pfn_conflict_generation,
            Adapter->AllocationShadowLookupGeneration))
        return STATUS_NOT_FOUND;
    View->Snapshot = Backing->ReadSnapshot;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitPublicationStageRangeLocked(
    PAGXW_ADAPTER Adapter, const AGXW_SUBMIT_PUBLICATION_VIEW *View,
    uint64_t GpuVa, uint64_t Length,
    PAGXW_DIRECT_FLUSH_RUN FlushRun,
    PAGXW_DIRECT_RANGE_PUBLICATION Publication)
{
    if (Publication != NULL)
        RtlZeroMemory(Publication, sizeof(*Publication));
    if (Adapter == NULL || View == NULL || View->Snapshot == NULL ||
        FlushRun == NULL || Publication == NULL || GpuVa == 0u ||
        Length == 0u)
        return STATUS_INVALID_PARAMETER;
    return AgxwReadRetentionSnapshotStagePublicationRangeLocked(
        Adapter, View->Snapshot, GpuVa, Length,
        FlushRun, Publication);
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingResetReadsLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing)
{
    if (Adapter == NULL || Backing == NULL ||
        Backing->GlobalPublished || Backing->VmPublished)
        return STATUS_INVALID_PARAMETER;
    AgxwQueueSubmitReadReleaseLocked(Adapter, Backing);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingClaimWritebackGateLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing)
{
    if (Adapter == NULL || Backing == NULL ||
        Backing->GlobalPublished || Backing->VmPublished ||
        Backing->WritebackCount == 0u || Backing->WritebackGateOwned ||
        InterlockedCompareExchange(
            &Adapter->AllocationShadowSubmissionOwned, 0, 0) == 0)
        return STATUS_INVALID_PARAMETER;
    Backing->WritebackGateOwned = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingMarkWritebackDirtyLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing)
{
    uint32_t index;

    if (Adapter == NULL || Backing == NULL || Backing->Token == 0u ||
        !Backing->GlobalPublished || !Backing->VmPublished ||
        Backing->WritebackDirty || Backing->WritebackFinalized ||
        (Backing->WritebackCount != 0u &&
         !Backing->WritebackGateOwned))
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < Backing->WritebackCapacity; index++) {
        NTSTATUS status;

        if (Backing->WritebackReferences[index].Allocation == NULL)
            continue;
        status = AgxwMarkAllocationShadowReferenceGpuDirtyLocked(
            Adapter, &Backing->WritebackReferences[index]);
        if (!NT_SUCCESS(status))
            return status;
    }
    Backing->WritebackDirty = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueSubmitWritebackBatchFromStartLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing,
    uint32_t StartOrderIndex)
{
    enum { AGXW_COMPLETION_BATCH_REFERENCES = 64u };
    PAGXW_SUBMISSION_SHADOW_REFERENCE run[
        AGXW_COMPLETION_BATCH_REFERENCES];
    PAGXW_SUBMISSION_SHADOW_REFERENCE current;
    uint32_t order_index;
    uint32_t run_count = 0u;
    NTSTATUS status;

    if (Adapter == NULL || Backing == NULL ||
        Backing->WritebackOrderPhysical == NULL ||
        StartOrderIndex >= Backing->WritebackCount)
        return STATUS_INVALID_PARAMETER;
    current = AgxwQueueSubmitWritebackFindLocked(
        Backing, Backing->WritebackOrderPhysical[StartOrderIndex]);
    if (current == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (current->Finalized != 0u)
        return STATUS_SUCCESS;
    /* GPU-only DEFAULT resources deliberately retain completed bytes in the
     * native backing, and canonical direct primaries are already the display
     * backing.  Neither class has anything to publish through a VidMm alias;
     * leave the ordered walker to finalize it without a batch copy. */
    if (!AgxwAllocationShadowReferenceNeedsCpuPublishLocked(
            Adapter, current))
        return STATUS_SUCCESS;
    run[run_count++] = current;
    for (order_index = StartOrderIndex + 1u;
         order_index < Backing->WritebackCount &&
         run_count < AGXW_COMPLETION_BATCH_REFERENCES;
         order_index++) {
        PAGXW_SUBMISSION_SHADOW_REFERENCE next =
            AgxwQueueSubmitWritebackFindLocked(
                Backing, Backing->WritebackOrderPhysical[order_index]);

        if (next == NULL)
            return STATUS_INVALID_DEVICE_STATE;
        if (next->Finalized != 0u ||
            next->Allocation != current->Allocation ||
            next->PageIndex != current->PageIndex + 1u)
            break;
        run[run_count++] = next;
        current = next;
    }
    if (run_count < 2u)
        return STATUS_SUCCESS;
    if (AgxwDiagnosticsCountersEnabled(Adapter))
        (void)InterlockedIncrement64(
            &Adapter->SubmitPerfWritebackBatchAttempts);
    status = AgxwCopyAllocationShadowReferenceRunForCpuLocked(
        Adapter, run, run_count);
    if (!NT_SUCCESS(status)) {
        if (AgxwDiagnosticsCountersEnabled(Adapter))
            (void)InterlockedIncrement64(
                &Adapter->SubmitPerfWritebackBatchFallbacks);
        /* Stop the ordered pass after the first cache/lifetime refusal. The
         * exact per-page publisher below owns every still-live reference. */
        return STATUS_NOT_SUPPORTED;
    }
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
        (void)InterlockedIncrement64(
            &Adapter->SubmitPerfWritebackBatchSuccesses);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfWritebackBatchRefs, (LONG64)run_count);
    }
    for (uint32_t index = 0u; index < run_count; index++) {
        status = AgxwDiscardAllocationShadowReferenceGpuDirtyLocked(
            Adapter, run[index]);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingFinalizeWritebackTokenLocked(
    PAGXW_ADAPTER Adapter, uint64_t Token, BOOLEAN Succeeded)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_SUBMIT_BACKING backing = NULL;
    LARGE_INTEGER perf_start;
    BOOLEAN perf_measure;
    uint64_t finalized_refs = 0u;
    uint32_t index;

    if (Adapter == NULL || Token == 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL)
        return STATUS_DEVICE_NOT_READY;
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        if (state->PendingBacking[index] != NULL &&
            state->PendingBacking[index]->Token == Token) {
            backing = state->PendingBacking[index];
            break;
        }
    }
    if (backing == NULL)
        return STATUS_NOT_FOUND;
    if (backing->WritebackFinalized)
        return backing->CompletionSucceeded == (Succeeded ? TRUE : FALSE) ?
            STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
    if (!backing->WritebackDirty ||
        (backing->WritebackCount != 0u &&
         (!backing->WritebackGateOwned ||
          backing->WritebackOrderPhysical == NULL)))
        return STATUS_INVALID_DEVICE_STATE;
    perf_measure = AgxwDiagnosticsCountersEnabled(Adapter);
    perf_start.QuadPart = perf_measure ?
        KeQueryPerformanceCounter(NULL).QuadPart : 0;

    /* The physical hash remains the exact deduplication/identity authority,
     * while the sidecar preserves first-seen allocation-page order. Form
     * batches from that order before touching individual pages. Any batch
     * refusal leaves every remaining reference for the exact legacy publisher
     * below. */
    if (Succeeded && !AgxwDiagnosticsCaptureEnabled(Adapter)) {
        for (index = 0u; index < backing->WritebackCount; index++) {
            PAGXW_SUBMISSION_SHADOW_REFERENCE reference;
            NTSTATUS status;

            reference = AgxwQueueSubmitWritebackFindLocked(
                backing, backing->WritebackOrderPhysical[index]);
            if (reference == NULL)
                return STATUS_INVALID_DEVICE_STATE;
            if (reference->Finalized != 0u)
                continue;
            status = AgxwQueueSubmitWritebackBatchFromStartLocked(
                Adapter, backing, index);
            if (status == STATUS_NOT_SUPPORTED)
                break;
            if (!NT_SUCCESS(status))
                return status;
        }
    }
    for (index = 0u; index < backing->WritebackCapacity; index++) {
        PAGXW_SUBMISSION_SHADOW_REFERENCE reference;
        NTSTATUS status;

        if (backing->WritebackReferences[index].Allocation == NULL)
            continue;
        finalized_refs++;
        reference = &backing->WritebackReferences[index];
        status = AgxwCompleteAllocationShadowReferenceLocked(
            Adapter, reference, Succeeded);
        if (!NT_SUCCESS(status))
            return status;
    }
    for (index = 0u; index < backing->PrimaryWriteCount; index++) {
        if (backing->PrimaryWriteAllocations[index] != NULL) {
            AgxwReleasePrimaryWriteAllocationLocked(
                Adapter, backing->PrimaryWriteAllocations[index], Succeeded);
            backing->PrimaryWriteAllocations[index] = NULL;
        }
    }
    backing->PrimaryWriteCount = 0u;
    for (index = 0u; index < backing->PrimaryReadCount; index++) {
        if (backing->PrimaryReadAllocations[index] != NULL) {
            AgxwReleasePrimaryReadAllocationLocked(
                Adapter, backing->PrimaryReadAllocations[index]);
            backing->PrimaryReadAllocations[index] = NULL;
        }
    }
    backing->PrimaryReadCount = 0u;
    if (perf_measure) {
        LARGE_INTEGER perf_end = KeQueryPerformanceCounter(NULL);

        (void)InterlockedIncrement64(&Adapter->SubmitPerfWritebackCalls);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfWritebackRefs, (LONG64)finalized_refs);
        if (perf_end.QuadPart >= perf_start.QuadPart) {
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitPerfWritebackTicks,
                perf_end.QuadPart - perf_start.QuadPart);
        }
    }
    if (backing->DiagFullscreenRenderSerial != 0u) {
        struct agxw_fullscreen_render_event *event;
        PAGXW_SUBMISSION_SHADOW_REFERENCE target = NULL;
        PAGXW_ALLOCATION allocation = NULL;
        uint64_t allocation_value = 0u;
        uint64_t target_page =
            backing->DiagFullscreenTargetPhysical &
            ~(uint64_t)(NTASI_AGX_BO_UAT_PAGE_SIZE - 1u);
        uint32_t sample_pages = 0u;
        uint32_t nonzero_pages = 0u;
        uint32_t byte_or = 0u;

        for (index = 0u; index < backing->WritebackCapacity; index++) {
            PAGXW_SUBMISSION_SHADOW_REFERENCE reference =
                &backing->WritebackReferences[index];

            if (reference->Allocation != NULL &&
                reference->PhysicalAddress == target_page) {
                target = reference;
                allocation = reference->Allocation;
                break;
            }
        }
        if (allocation != NULL) {
            allocation_value = AGXW_DIAG_NO_POINTER(allocation); /* K1 */
            for (index = 0u; index < backing->WritebackCapacity; index++) {
                PAGXW_SUBMISSION_SHADOW_REFERENCE reference =
                    &backing->WritebackReferences[index];

                if (reference->Allocation != allocation ||
                    reference->DiagnosticSampled == 0u)
                    continue;
                sample_pages++;
                byte_or |= reference->DiagnosticByteOr;
                if (reference->DiagnosticByteOr != 0u)
                    nonzero_pages++;
            }
        }
        event = &Adapter->FullscreenRenderEvents[
            (backing->DiagFullscreenRenderSerial - 1u) %
                AGXW_SCANOUT_EVENT_RING_COUNT];
        if (event->serial == backing->DiagFullscreenRenderSerial) {
            event->allocation_low = (uint32_t)allocation_value;
            event->allocation_high = (uint32_t)(allocation_value >> 32);
            event->allocation_page_index =
                target != NULL ? (uint32_t)target->PageIndex : UINT32_MAX;
            event->completion_sample_pages = sample_pages;
            event->completion_nonzero_pages = nonzero_pages;
            event->completion_byte_or = byte_or;
            event->completion_state =
                Succeeded ? (target != NULL ? 1u : 2u) : 3u;
            KeMemoryBarrier();
            (void)InterlockedExchange(
                (volatile LONG *)&event->completion_serial,
                (LONG)backing->DiagFullscreenRenderSerial);
        }
    }
    backing->CompletionSucceeded = Succeeded ? TRUE : FALSE;
    backing->WritebackFinalized = TRUE;
    if (backing->WritebackGateOwned) {
        backing->WritebackGateOwned = FALSE;
        AgxwReleaseAllocationShadowSubmission(Adapter);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueSubmitScenesReleaseLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    BOOLEAN InvalidateRebind)
{
    uint32_t index;
    NTSTATUS status;

    if (Adapter == NULL || Backing == NULL || Backing->QueueId == 0u ||
        Backing->QueueGeneration == 0u)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; index++) {
        uint64_t bit = UINT64_C(1) << index;

        if ((Backing->SceneMask & bit) == 0u)
            continue;
        status = AgxwQueueSceneCompleteLocked(
            Adapter, Backing->QueueId, Backing->QueueGeneration,
            Backing->SceneSlot[index]);
        if (!NT_SUCCESS(status))
            return status;
        Backing->SceneMask &= ~bit;
        Backing->SceneSlot[index] = UINT32_MAX;
    }
    /* Linux keeps Buffer::last_token after a completed scene so the same
     * Buffer can reacquire its firmware slot without another InitBuffer.
     * Invalidate only when the rebind never became a successful firmware
     * submission (pre-publication abort or a faulted terminal).  Invalidating
     * every successful rebind rotated all 127 global slots and forced an
     * InitBuffer on every frame, contradicting the upstream lifetime model. */
    if (Backing->RebindMask != 0u && InvalidateRebind) {
        status = AgxwQueueSceneInvalidateLocked(
            Adapter, Backing->QueueId, Backing->QueueGeneration);
        if (!NT_SUCCESS(status))
            return status;
    }
    Backing->RebindMask = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueSubmitTpcDisposeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing)
{
    int result;
    NTSTATUS status;

    if (Adapter == NULL || Backing == NULL || Backing->VmRuntime == NULL)
        return STATUS_INVALID_PARAMETER;
    /* Every early return here becomes "the adapter is dead" two layers up
     * (AgxwQueueSubmitBackingAbortLocked poisons at sites 56/57), so each step
     * records its own first-wins site and status.  Without that, a transient
     * allocation hiccup and a genuine ledger corruption were the same event. */
    if (Backing->TpcPublished) {
        status = AgxwQueueTpcCompleteLocked(
            Adapter, Backing->QueueId, Backing->QueueGeneration,
            Backing->SubmissionToken);
        if (!NT_SUCCESS(status)) {
            AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 73);
            (void)InterlockedCompareExchange(
                &Adapter->QueueTpcRollbackStatus, (LONG)status, 0);
            return status;
        }
        Backing->TpcPublished = FALSE;
    }
    if (Backing->TpcPrepared) {
        status = AgxwQueueTpcAbortLocked(
            Adapter, Backing->QueueId, Backing->QueueGeneration,
            Backing->SubmissionToken);
        if (!NT_SUCCESS(status)) {
            AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 74);
            (void)InterlockedCompareExchange(
                &Adapter->QueueTpcRollbackStatus, (LONG)status, 0);
            return status;
        }
        Backing->TpcPrepared = FALSE;
    }
    if (Backing->TpcDetachedValid) {
        result = ntasi_agx_vm_heap_allocation_retire(
            &Backing->VmRuntime->Set, &Backing->TpcDetachedAllocation);
        if (result != NTASI_AGX_VM_HEAP_OK) {
            AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 75);
            (void)InterlockedCompareExchange(
                &Adapter->QueueTpcRollbackVmResult, (LONG)result, 0);
            return AgxwQueueVmHeapStatus(result);
        }
        RtlZeroMemory(
            &Backing->TpcDetachedAllocation,
            sizeof(Backing->TpcDetachedAllocation));
        Backing->TpcDetachedValid = FALSE;
    }
    if (Backing->TpcVmOpen) {
        result = Backing->TpcVmPublished ?
            ntasi_agx_vm_heap_transaction_retire(
                &Backing->VmRuntime->Set, &Backing->TpcVmTransaction) :
            ntasi_agx_vm_heap_transaction_abort(
                &Backing->VmRuntime->Set, &Backing->TpcVmTransaction);
        if (result != NTASI_AGX_VM_HEAP_OK) {
            AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 76);
            (void)InterlockedCompareExchange(
                &Adapter->QueueTpcRollbackVmResult, (LONG)result, 0);
            return AgxwQueueVmHeapStatus(result);
        }
        Backing->TpcVmOpen = FALSE;
        Backing->TpcVmPublished = FALSE;
    }
    return STATUS_SUCCESS;
}

static BOOLEAN AgxwQueueSubmitBackingRetainOrphanLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _Inout_ PAGXW_SUBMIT_BACKING Backing)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t index;

    if (Adapter == NULL || Backing == NULL ||
        Adapter->QueueBackendState == NULL)
        return FALSE;
    state = Adapter->QueueBackendState;
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        if (state->PendingBacking[index] == Backing)
            return TRUE;
        if (state->PendingBacking[index] == NULL) {
            state->PendingBacking[index] = Backing;
            return TRUE;
        }
    }
    return FALSE;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingAbortLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing)
{
    int vm_result = NTASI_AGX_VM_HEAP_OK;
    int global_result = NTASI_AGX_HEAP_SET_OK;

    if (Adapter == NULL || Backing == NULL ||
        Backing->VmRuntime == NULL || Backing->Device == NULL ||
        (!Backing->GlobalOpen && !Backing->VmOpen) ||
        Backing->Token != 0u)
        return STATUS_INVALID_PARAMETER;
    if (!NT_SUCCESS(AgxwQueueSubmitTpcDisposeLocked(Adapter, Backing)) ||
        !NT_SUCCESS(AgxwQueueSubmitScenesReleaseLocked(
            Adapter, Backing, TRUE))) {
        AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 56);
        AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 57);
        (void)AgxwQueueSubmitBackingRetainOrphanLocked(Adapter, Backing);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (Backing->VmOpen) {
        vm_result = Backing->VmPublished ?
            ntasi_agx_vm_heap_transaction_retire(
                &Backing->VmRuntime->Set, &Backing->VmTransaction) :
            ntasi_agx_vm_heap_transaction_abort(
                &Backing->VmRuntime->Set, &Backing->VmTransaction);
        if (vm_result == NTASI_AGX_VM_HEAP_OK) {
            Backing->VmOpen = FALSE;
            Backing->VmPublished = FALSE;
        }
    }
    if (Backing->GlobalOpen) {
        global_result = Backing->GlobalPublished ?
            ntasi_agx_heap_transaction_retire(
                Adapter->HeapSetState, &Backing->GlobalTransaction) :
            ntasi_agx_heap_transaction_abort(
                Adapter->HeapSetState, &Backing->GlobalTransaction);
        if (global_result == NTASI_AGX_HEAP_SET_OK) {
            Backing->GlobalOpen = FALSE;
            Backing->GlobalPublished = FALSE;
        }
    }
    if (vm_result != NTASI_AGX_VM_HEAP_OK ||
        global_result != NTASI_AGX_HEAP_SET_OK) {
        AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 58);
        AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 59);
        /* A partially-published transaction is never allowed to become an
         * unreachable pool leak. Retain its exact remaining ownership in the
         * backend ledger so StopDevice refuses teardown and a debugger can
         * identify the invariant failure. */
        (void)AgxwQueueSubmitBackingRetainOrphanLocked(Adapter, Backing);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    AgxwQueueSubmitWritebackReleaseLocked(Adapter, Backing);
    AgxwQueueSubmitReadReleaseLocked(Adapter, Backing);
    ExFreePoolWithTag(Backing, AGXW_QUEUE_SUBMIT_TAG);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingPublishLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing)
{
    NTSTATUS status;

    if (Adapter == NULL || Backing == NULL ||
        !Backing->GlobalOpen || !Backing->VmOpen ||
        Backing->GlobalPublished || Backing->VmPublished ||
        (Backing->SceneMask != 0u && !Backing->TpcPrepared) ||
        (Backing->SceneMask == 0u && Backing->TpcPrepared))
        return STATUS_INVALID_PARAMETER;
    status = AgxwQueueFlushSubmissionTransactionLocked(
        Adapter, &Backing->GlobalTransaction);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwQueueVmHeapFlushTransactionLocked(
        Backing->VmRuntime, &Backing->VmTransaction);
    if (!NT_SUCCESS(status))
        return status;
    if (Backing->TpcVmOpen) {
        status = AgxwQueueVmHeapFlushTransactionLocked(
            Backing->VmRuntime, &Backing->TpcVmTransaction);
        if (!NT_SUCCESS(status))
            return status;
    }
    if (ntasi_agx_vm_heap_transaction_publish(
            &Backing->VmRuntime->Set, &Backing->VmTransaction) !=
        NTASI_AGX_VM_HEAP_OK) {
        AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 60);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Backing->VmPublished = TRUE;
    if (Backing->TpcVmOpen) {
        if (Backing->TpcVmTransaction.allocation_count != 1u ||
            ntasi_agx_vm_heap_transaction_publish(
                &Backing->VmRuntime->Set, &Backing->TpcVmTransaction) !=
                NTASI_AGX_VM_HEAP_OK) {
            AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 61);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        Backing->TpcVmPublished = TRUE;
        Backing->TpcDetachedAllocation =
            Backing->TpcVmTransaction.allocations[0];
        Backing->TpcDetachedValid = TRUE;
        RtlZeroMemory(
            &Backing->TpcVmTransaction,
            sizeof(Backing->TpcVmTransaction));
        Backing->TpcVmOpen = FALSE;
        Backing->TpcVmPublished = FALSE;
    }
    if (ntasi_agx_heap_transaction_publish(
            Adapter->HeapSetState, &Backing->GlobalTransaction) !=
        NTASI_AGX_HEAP_SET_OK) {
        AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 62);
        AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 63);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Backing->GlobalPublished = TRUE;
    if (Backing->TpcPrepared) {
        NTSTATUS status = AgxwQueueTpcPublishLocked(
            Adapter, Backing->QueueId, Backing->QueueGeneration,
            Backing->SubmissionToken);

        if (!NT_SUCCESS(status))
            return status;
        Backing->TpcPrepared = FALSE;
        Backing->TpcPublished = TRUE;
        /* The queue TPC tracker now owns the compact generation record. */
        if (Backing->TpcDetachedValid) {
            RtlZeroMemory(
                &Backing->TpcDetachedAllocation,
                sizeof(Backing->TpcDetachedAllocation));
            Backing->TpcDetachedValid = FALSE;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueSubmissionPendingCounterLocked(
    _In_ PAGXW_ADAPTER Adapter, _Out_ volatile LONG **Counter)
{
    PAGXW_INITDATA_ALLOCATION globals;
    uint32_t *field = NULL;
    BOOLEAN g13;
    size_t globals_size;
    size_t globals_map_size;
    int result;

    if (Counter != NULL)
        *Counter = NULL;
    if (Adapter == NULL || Counter == NULL ||
        !Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        Adapter->InitdataAllocationCount <=
            NTASI_AGX_INITDATA_ALLOC_GLOBALS)
        return STATUS_INVALID_DEVICE_STATE;
    g13 = Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION;
    globals_size = g13 ? NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE
                       : NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE;
    globals_map_size = g13 ? NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_MAP_SIZE
                           : NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_MAP_SIZE;
    globals = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_GLOBALS];
    if (!globals->PrimaryMapped || globals->Backing.CpuAddress == NULL ||
        globals->Backing.Mdl == NULL ||
        globals->Backing.Size != globals_map_size)
        return STATUS_INVALID_DEVICE_STATE;
    result = g13
        ? ntasi_agx_initdata_g13_v13_5_pending_submissions(
              globals->Backing.CpuAddress, globals_size, &field)
        : ntasi_agx_initdata_g14x_v13_5_pending_submissions(
              globals->Backing.CpuAddress, globals_size, &field);
    if (result != (g13 ? NTASI_AGX_INITDATA_G13_V13_5_OK
                       : NTASI_AGX_INITDATA_G14X_V13_5_OK) ||
        field == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    *Counter = (volatile LONG *)field;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueCaptureIdleLedgerLocked(
    PAGXW_ADAPTER Adapter, struct agxw_tdr_idle_snapshot *Snapshot)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    volatile LONG *firmware_pending;
    NTSTATUS status;
    uint32_t index;

    if (Adapter == NULL || Snapshot == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned)
        return STATUS_DEVICE_NOT_READY;

    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        if (state->SubmissionStore.records[index].state !=
            NTASI_AGX_QUEUE_RECORD_FREE)
            Snapshot->queue_records++;
        if (state->PendingBacking[index] != NULL)
            Snapshot->pending_backings++;
    }
    for (index = 0u; index < NTASI_AGX_SUBMISSION_OWNER_MAX; index++) {
        const struct ntasi_agx_submission_owner_record *owner =
            &Adapter->CompletionStore.owners.records[index];
        const struct agxw_completion_fence_owner *fence =
            &Adapter->CompletionStore.fences[index];

        if (owner->state != NTASI_AGX_SUBMISSION_OWNER_FREE)
            Snapshot->submission_owners++;
        if (fence->token != 0u || fence->queue_id != 0u ||
            fence->queue_generation != 0u ||
            fence->submission_fence_id != 0u || fence->published ||
            fence->notification_in_progress || fence->scheduler_notified)
            Snapshot->completion_fences++;
    }
    status = AgxwQueueSubmissionPendingCounterLocked(
        Adapter, &firmware_pending);
    if (!NT_SUCCESS(status))
        return status;
    Snapshot->firmware_pending_submissions =
        (uint32_t)InterlockedCompareExchange(firmware_pending, 0, 0);
    if (AgxwQueueHeapFlushPendingLocked(state)) {
        Snapshot->devctrl_in_flight = 1u;
    } else {
        for (index = 0u; index < AGXW_MAX_CONTEXTS; index++) {
            const AGXW_QUEUE_RUNTIME *runtime = state->Queues[index];

            if (runtime != NULL &&
                AgxwQueueContextDestroyInFlightLocked(runtime)) {
                Snapshot->devctrl_in_flight = 1u;
                break;
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueSubmissionPendingUpdateLocked(
    _In_ PAGXW_ADAPTER Adapter, int32_t Delta)
{
    volatile LONG *counter;
    LONG current;
    LONG observed;
    NTSTATUS status;

    if (Delta != 1 && Delta != -1)
        return STATUS_INVALID_PARAMETER;
    status = AgxwQueueSubmissionPendingCounterLocked(Adapter, &counter);
    if (!NT_SUCCESS(status))
        return status;
    if (Delta < 0)
        KeMemoryBarrier();
    current = *counter;
    for (;;) {
        if (current < 0 ||
            (Delta > 0 ? current == INT32_MAX : current == 0))
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        observed = InterlockedCompareExchange(
            counter, current + Delta, current);
        if (observed == current)
            break;
        current = observed;
    }
    if (Delta > 0)
        KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static int AgxwQueueSubmissionOperationUpdatePending(
    void *Context, int32_t Delta)
{
    struct agxw_queue_operation_context *context =
        (struct agxw_queue_operation_context *)Context;

    if (context == NULL || context->Adapter == NULL)
        return -1;
    context->PlatformStatus = AgxwQueueSubmissionPendingUpdateLocked(
        context->Adapter, Delta);
    return NT_SUCCESS(context->PlatformStatus) ? 0 : -1;
}

static enum ntasi_agx_transport_send_result
AgxwQueueSubmissionOperationSend(
    void *Context, uint8_t Endpoint, uint64_t Message)
{
    struct agxw_queue_operation_context *context =
        (struct agxw_queue_operation_context *)Context;
    struct ntasi_asc_transport one_attempt;
    struct ntasi_asc_message message;
    int result;

    if (context == NULL || context->Adapter == NULL ||
        Endpoint != NTASI_AGX_EP_DOORBELL ||
        Message != ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_KICKFW))
        return NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
    (VOID)InterlockedIncrement(&context->Adapter->KickSendAttempts);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !context->Adapter->FirmwareBooted ||
        !context->Adapter->InitdataPublished ||
        !context->Adapter->RtkitInitialized ||
        !context->Adapter->AscCpuStarted ||
        !ntasi_asc_cpu_running(&context->Adapter->AscTransport)) {
        (VOID)InterlockedIncrement(&context->Adapter->KickSendNotReady);
        context->PlatformStatus = STATUS_DEVICE_NOT_READY;
        return NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
    }
    one_attempt = context->Adapter->AscTransport;
    one_attempt.poll_limit = 1u;
    message.endpoint = Endpoint;
    message.payload = Message;
    result = ntasi_asc_send(&one_attempt, &message);
    if (result == NTASI_ASC_OK) {
        context->PlatformStatus = STATUS_SUCCESS;
    } else if (result == NTASI_ASC_ERR_SEND_TIMEOUT) {
        /* poll_limit is 1: a momentarily full inbox drops the kick here. */
        (VOID)InterlockedIncrement(&context->Adapter->KickSendTimeouts);
        context->PlatformStatus = STATUS_IO_TIMEOUT;
    } else {
        (VOID)InterlockedIncrement(&context->Adapter->KickSendFailures);
        context->PlatformStatus = STATUS_IO_DEVICE_ERROR;
    }
    return ntasi_agx_transport_classify_apple_asc_send_result(result);
}

static NTSTATUS AgxwQueueSubmissionOperationStatus(
    int Result, NTSTATUS PlatformStatus)
{
    switch (Result) {
    case NTASI_AGX_TRANSPORT_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_TRANSPORT_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_TRANSPORT_ERR_STATE:
    case NTASI_AGX_TRANSPORT_ERR_STALE:
        return STATUS_INVALID_DEVICE_STATE;
    case NTASI_AGX_TRANSPORT_ERR_PLATFORM:
    case NTASI_AGX_TRANSPORT_ERR_IRREVERSIBLE:
    default:
        return NT_SUCCESS(PlatformStatus) ? STATUS_IO_DEVICE_ERROR :
                                            PlatformStatus;
    }
}

static NTSTATUS AgxwQueueSubmitBackingOperationReleaseLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing)
{
    struct agxw_queue_operation_context context;
    struct ntasi_agx_operation_platform platform;
    int result;

    if (Adapter == NULL || Backing == NULL || !Backing->OperationPrepared ||
        Backing->Token == 0u ||
        Backing->FirmwareOperation.token != Backing->Token)
        return STATUS_INVALID_PARAMETER;
    if (ntasi_agx_operation_is_released(
            Backing->Token, &Backing->FirmwareOperation))
        return STATUS_SUCCESS;
    RtlZeroMemory(&context, sizeof(context));
    RtlZeroMemory(&platform, sizeof(platform));
    context.Adapter = Adapter;
    context.PlatformStatus = STATUS_SUCCESS;
    platform.context = &context;
    platform.update_pending = AgxwQueueSubmissionOperationUpdatePending;
    platform.send = AgxwQueueSubmissionOperationSend;
    result = ntasi_agx_operation_release(
        Backing->Token, &platform, &Backing->FirmwareOperation);
    return AgxwQueueSubmissionOperationStatus(
        result, context.PlatformStatus);
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingRetireLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing)
{
    int vm_result = NTASI_AGX_VM_HEAP_OK;
    int global_result = NTASI_AGX_HEAP_SET_OK;
    NTSTATUS status;

    if (Adapter == NULL || Backing == NULL ||
        (!Backing->GlobalOpen && !Backing->VmOpen) ||
        Backing->Token != 0u ||
        (Backing->OperationPrepared &&
         !ntasi_agx_operation_is_released(
             Backing->FirmwareOperation.token,
             &Backing->FirmwareOperation)))
        return STATUS_INVALID_PARAMETER;
    status = AgxwQueueSubmitTpcDisposeLocked(Adapter, Backing);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwQueueSubmitScenesReleaseLocked(
        Adapter, Backing,
        Backing->CompletionSucceeded ? FALSE : TRUE);
    if (!NT_SUCCESS(status))
        return status;
    if (Backing->VmOpen) {
        if (!Backing->VmPublished)
            return STATUS_INVALID_DEVICE_STATE;
        vm_result = ntasi_agx_vm_heap_transaction_retire(
            &Backing->VmRuntime->Set, &Backing->VmTransaction);
        if (vm_result == NTASI_AGX_VM_HEAP_OK) {
            Backing->VmPublished = FALSE;
            Backing->VmOpen = FALSE;
        }
    }
    if (Backing->GlobalOpen) {
        if (!Backing->GlobalPublished)
            return STATUS_INVALID_DEVICE_STATE;
        global_result = ntasi_agx_heap_transaction_retire(
            Adapter->HeapSetState, &Backing->GlobalTransaction);
        if (global_result == NTASI_AGX_HEAP_SET_OK) {
            Backing->GlobalPublished = FALSE;
            Backing->GlobalOpen = FALSE;
        }
    }
    if (vm_result != NTASI_AGX_VM_HEAP_OK ||
        global_result != NTASI_AGX_HEAP_SET_OK) {
        AGXW_QUEUE_NOTE_POISON(Backing->VmRuntime, 64);
        AGXW_QUEUE_NOTE_POISON(Adapter->QueueBackendState, 65);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    AgxwQueueSubmitWritebackReleaseLocked(Adapter, Backing);
    AgxwQueueSubmitReadReleaseLocked(Adapter, Backing);
    ExFreePoolWithTag(Backing, AGXW_QUEUE_SUBMIT_TAG);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingAttachTokenLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing,
    const struct agxw_submit_transaction *Transaction)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    uint32_t free_index = UINT32_MAX;
    uint32_t index;

    if (Adapter == NULL || Backing == NULL || Transaction == NULL ||
        !Backing->GlobalPublished || !Backing->VmPublished ||
        Backing->Token != 0u ||
        Backing->SubmissionToken != Transaction->reservation.token ||
        Transaction->state != AGXW_SUBMIT_TRANSACTION_PREPARED ||
        Transaction->reservation.token == 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    if (AgxwQueueSubmitRuntimeLocked(state, Transaction) == NULL)
        return STATUS_INVALID_HANDLE;
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        PAGXW_SUBMIT_BACKING current = state->PendingBacking[index];

        if (current == NULL) {
            if (free_index == UINT32_MAX)
                free_index = index;
            continue;
        }
        if (current->Token == Transaction->reservation.token)
            return STATUS_OBJECT_NAME_COLLISION;
    }
    if (free_index == UINT32_MAX)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (ntasi_agx_operation_prepare(
            Transaction->reservation.token,
            &Backing->FirmwareOperation) != NTASI_AGX_TRANSPORT_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Backing->OperationPrepared = TRUE;
    Backing->Token = Transaction->reservation.token;
    Backing->QueueId = Transaction->reservation.queue_id;
    Backing->QueueGeneration = Transaction->reservation.queue_generation;
    state->PendingBacking[free_index] = Backing;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingOperationAcquireLocked(
    PAGXW_ADAPTER Adapter, PAGXW_SUBMIT_BACKING Backing)
{
    struct agxw_queue_operation_context context;
    struct ntasi_agx_operation_platform platform;
    PAGXW_QUEUE_BACKEND_STATE state;
    int result;

    if (Adapter == NULL || Backing == NULL || !Backing->OperationPrepared ||
        Backing->Token == 0u ||
        Backing->FirmwareOperation.token != Backing->Token)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned ||
        InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    RtlZeroMemory(&context, sizeof(context));
    RtlZeroMemory(&platform, sizeof(platform));
    context.Adapter = Adapter;
    context.PlatformStatus = STATUS_SUCCESS;
    platform.context = &context;
    platform.update_pending = AgxwQueueSubmissionOperationUpdatePending;
    platform.send = AgxwQueueSubmissionOperationSend;
    result = ntasi_agx_operation_commit(
        Backing->Token, &platform, &Backing->FirmwareOperation);
    return AgxwQueueSubmissionOperationStatus(
        result, context.PlatformStatus);
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitBackingRetireTokenLocked(
    PAGXW_ADAPTER Adapter, uint64_t Token)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_SUBMIT_BACKING backing = NULL;
    uint32_t index;
    NTSTATUS status;

    if (Adapter == NULL || Token == 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL)
        return STATUS_DEVICE_NOT_READY;
    for (index = 0u; index < NTASI_AGX_QUEUE_MAX_SUBMISSIONS; index++) {
        if (state->PendingBacking[index] != NULL &&
            state->PendingBacking[index]->Token == Token) {
            backing = state->PendingBacking[index];
            break;
        }
    }
    if (backing == NULL)
        return STATUS_NOT_FOUND;
    if (backing->WritebackDirty && !backing->WritebackFinalized)
        return STATUS_INVALID_DEVICE_STATE;
    /* One-shot, but not cheap: this scans SEVEN whole bindings word by word
     * (scene, tilemap, heapmeta, cluster tilemaps, cluster meta, preempt, TPC
     * -- megabytes between them) to hash them.  It belongs to the same capture
     * family as the submit diagnostics and is gated with them.  The seed in
     * AppleAgxWddmSubmit.c also leaves SubmitRenderPostGeneration stamped
     * "not captured", so the explicit test here is belt and braces rather than
     * the only guard. */
    if (AgxwDiagnosticsCaptureEnabled(Adapter) &&
        InterlockedCompareExchange(
            &Adapter->SubmitRenderPostGeneration, 0, 0) == 0) {
        static const uint16_t post_role[7] = {
            NTASI_AGX_MEMORY_SCENE,
            NTASI_AGX_MEMORY_TVB_TILEMAP,
            NTASI_AGX_MEMORY_TVB_HEAPMETA,
            NTASI_AGX_MEMORY_CLUSTER_TILEMAPS,
            NTASI_AGX_MEMORY_CLUSTER_META,
            NTASI_AGX_MEMORY_RENDER_PREEMPT,
            NTASI_AGX_MEMORY_TPC,
        };
        struct ntasi_agx_submission_binding scene;

        RtlZeroMemory(&scene, sizeof(scene));
        if (ntasi_agx_submission_binding_find(
                &backing->Bindings, 0u, NTASI_AGX_MEMORY_SCENE, &scene) ==
                NTASI_AGX_SUBMISSION_BINDINGS_OK) {
            uint32_t role_index;

            KeMemoryBarrier();
            for (role_index = 0u; role_index < RTL_NUMBER_OF(post_role);
                 role_index++) {
                struct ntasi_agx_submission_binding binding;
                const uint8_t *bytes;
                uint32_t scan_words;
                uint32_t nonzero_words = 0u;
                uint32_t first_nonzero = UINT32_MAX;
                uint32_t last_nonzero = UINT32_MAX;
                uint32_t xor_value = 0u;
                uint32_t hash = 2166136261u;
                uint64_t available_words;

                RtlZeroMemory(&binding, sizeof(binding));
                if (ntasi_agx_submission_binding_find(
                        &backing->Bindings, 0u, post_role[role_index],
                        &binding) != NTASI_AGX_SUBMISSION_BINDINGS_OK ||
                    binding.cpu_address == 0u || binding.size == 0u)
                    continue;
                bytes = (const uint8_t *)(uintptr_t)binding.cpu_address;
                available_words = binding.size / sizeof(uint32_t);
                scan_words = available_words > UINT32_MAX ?
                    UINT32_MAX : (uint32_t)available_words;
                for (uint32_t scan = 0u; scan < scan_words; scan++) {
                    uint32_t value;

                    RtlCopyMemory(
                        &value, bytes + (SIZE_T)scan * sizeof(value),
                        sizeof(value));
                    if (value != 0u) {
                        if (first_nonzero == UINT32_MAX)
                            first_nonzero = scan;
                        last_nonzero = scan;
                        nonzero_words++;
                    }
                    xor_value ^= value;
                    hash ^= value;
                    hash *= 16777619u;
                }
                (void)InterlockedExchange(
                    &Adapter->SubmitRenderPostSizeLow[role_index],
                    (LONG)binding.size);
                (void)InterlockedExchange(
                    &Adapter->SubmitRenderPostSizeHigh[role_index],
                    (LONG)(binding.size >> 32));
                (void)InterlockedExchange(
                    &Adapter->SubmitRenderPostNonzeroWords[role_index],
                    (LONG)nonzero_words);
                (void)InterlockedExchange(
                    &Adapter->SubmitRenderPostFirstNonzero[role_index],
                    (LONG)first_nonzero);
                (void)InterlockedExchange(
                    &Adapter->SubmitRenderPostLastNonzero[role_index],
                    (LONG)last_nonzero);
                (void)InterlockedExchange(
                    &Adapter->SubmitRenderPostXor[role_index],
                    (LONG)xor_value);
                (void)InterlockedExchange(
                    &Adapter->SubmitRenderPostHash[role_index],
                    (LONG)hash);
            }
            KeMemoryBarrier();
            (void)InterlockedExchange(
                &Adapter->SubmitRenderPostGeneration, 1);
        }
    }
    status = AgxwQueueSubmitBackingOperationReleaseLocked(
        Adapter, backing);
    if (!NT_SUCCESS(status))
        return status;
    state->PendingBacking[index] = NULL;
    backing->Token = 0u;
    status = AgxwQueueSubmitBackingRetireLocked(Adapter, backing);
    if (!NT_SUCCESS(status)) {
        backing->Token = Token;
        state->PendingBacking[index] = backing;
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueueSubmitTransactionStatus(int Result)
{
    switch (Result) {
    case AGXW_SUBMIT_TRANSACTION_OK:
        return STATUS_SUCCESS;
    case AGXW_SUBMIT_TRANSACTION_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_SUBMIT_TRANSACTION_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case AGXW_SUBMIT_TRANSACTION_ERR_QUEUE:
        return STATUS_DEVICE_BUSY;
    case AGXW_SUBMIT_TRANSACTION_ERR_MATERIALIZE:
    case AGXW_SUBMIT_TRANSACTION_ERR_RING:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    case AGXW_SUBMIT_TRANSACTION_ERR_DURABILITY:
    default:
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitTransactionReserveLocked(
    PAGXW_ADAPTER Adapter, const AGXW_SUBMIT_CONTEXT_VIEW *View,
    const struct ntasi_agx_submit_plan *Submit,
    const uint32_t CommandCount[NTASI_AGX_QUEUE_PIPE_COUNT],
    struct agxw_submit_transaction *Transaction)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    uint64_t counter_end;
    int result;

    if (Adapter == NULL || View == NULL || Submit == NULL ||
        CommandCount == NULL || Transaction == NULL ||
        View->ContextId == 0u || View->ContextId > AGXW_MAX_CONTEXTS ||
        Transaction->state != AGXW_SUBMIT_TRANSACTION_EMPTY)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned ||
        InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = state->Queues[View->ContextId - 1u];
    if (runtime == NULL || !runtime->Published || !runtime->LedgerCreated ||
        runtime->QueueId != View->ContextId ||
        runtime->QueueGeneration != View->QueueGeneration ||
        runtime->VmId != View->VmId ||
        View->FirmwareQueueId != runtime->FirmwareQueueId ||
        View->Queue.queue_id != runtime->FirmwareQueueId ||
        View->Queue.ring_entry_count != NTASI_AGX_G14X_WQ_ENTRY_COUNT ||
        runtime->ReservedToken != 0u || runtime->ReservedCounterEnd != 0u ||
        Submit->notification_count == 0u ||
        runtime->SubmissionCounter >
            UINT64_MAX - (uint64_t)Submit->notification_count)
        return STATUS_INVALID_HANDLE;

    counter_end = runtime->SubmissionCounter +
                  (uint64_t)Submit->notification_count;
    runtime->ReservedCounterEnd = counter_end;
    result = agxw_submit_transaction_reserve(
        &state->SubmissionStore, View->ContextId, CommandCount,
        Submit->event_count, Transaction);
    if (result != AGXW_SUBMIT_TRANSACTION_OK) {
        runtime->ReservedCounterEnd = 0u;
        return AgxwQueueSubmitTransactionStatus(result);
    }
    runtime->ReservedToken = Transaction->reservation.token;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitTransactionMaterializeLocked(
    PAGXW_ADAPTER Adapter, const AGXW_SUBMIT_CONTEXT_VIEW *View,
    const struct ntasi_agx_submit_plan *Submit,
    const struct ntasi_agx_submission_memory_plan *Memory,
    const AGXW_SUBMIT_BACKING *Backing,
    struct agxw_submit_transaction *Transaction)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    struct ntasi_agx_submission_queue_resources resources;
    uint64_t work_stats[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t pipe;
    uint64_t counter_end;
    int result;

    if (Adapter == NULL || View == NULL || Submit == NULL || Memory == NULL ||
        Backing == NULL || Transaction == NULL || View->ContextId == 0u ||
        View->ContextId > AGXW_MAX_CONTEXTS ||
        Backing->Device == NULL || Backing->Device->VmId != View->VmId ||
        !Backing->GlobalOpen || !Backing->VmOpen ||
        Backing->GlobalPublished || Backing->VmPublished ||
        Transaction->state != AGXW_SUBMIT_TRANSACTION_RESERVED)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || !state->Enabled || state->Poisoned ||
        InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = state->Queues[View->ContextId - 1u];
    if (runtime == NULL || !runtime->Published || !runtime->LedgerCreated ||
        runtime->QueueId != View->ContextId ||
        runtime->QueueGeneration != View->QueueGeneration ||
        runtime->VmId != View->VmId ||
        View->FirmwareQueueId != runtime->FirmwareQueueId ||
        View->Queue.queue_id != runtime->FirmwareQueueId ||
        View->Queue.ring_entry_count != NTASI_AGX_G14X_WQ_ENTRY_COUNT ||
        View->Buffer.info_dva != runtime->BufferMaterialized.info_dva ||
        View->Buffer.kernel_dva != runtime->BufferMaterialized.kernel_dva ||
        View->Buffer.stats_dva != runtime->BufferMaterialized.stats_dva ||
        View->Buffer.tvb_block_count !=
            runtime->BufferMaterialized.tvb_block_count ||
        runtime->ReservedToken != Transaction->reservation.token ||
        runtime->ReservedCounterEnd == 0u ||
        Backing->SubmissionToken != Transaction->reservation.token ||
        Backing->QueueId != View->ContextId ||
        Backing->QueueGeneration != View->QueueGeneration ||
        Submit->notification_count == 0u ||
        runtime->SubmissionCounter >
            UINT64_MAX - (uint64_t)Submit->notification_count)
        return STATUS_INVALID_HANDLE;

    RtlZeroMemory(&resources, sizeof(resources));
    if (ntasi_agx_initdata_g14x_v13_5_work_stats_addresses(
            &Adapter->InitdataAddresses, work_stats) !=
        NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    resources.queue_id = View->ContextId;
    resources.gpu_generation = Adapter->Identity.gpu_generation;
    if (resources.gpu_generation == AGXW_T6000_GPU_GENERATION &&
        Adapter->MeasuredParamsValid &&
        Adapter->MeasuredParams.num_cores_per_cluster != 0u &&
        Adapter->MeasuredParams.num_cores_per_cluster < 32u) {
        uint32_t shift = Adapter->MeasuredParams.num_cores_per_cluster;

        /* JobParameters1.core_mask is the packed SGX register pair, while
         * MeasuredParams stores the split per-cluster masks. */
        resources.core_mask[0] =
            (uint32_t)Adapter->MeasuredParams.core_masks[0] |
            ((uint32_t)Adapter->MeasuredParams.core_masks[1] << shift);
    }
    resources.firmware_queue_id = View->FirmwareQueueId;
    resources.vm_slot = View->VmId;
    resources.counter_base = runtime->SubmissionCounter;
    resources.notifier_dva = View->Queue.notifier;
    resources.usc_exec_base = View->UscExecBase;
    resources.buffer_info_dva = View->Buffer.info_dva;
    resources.buffer_kernel_dva = View->Buffer.kernel_dva;
    resources.buffer_stats_dva = View->Buffer.stats_dva;
    resources.tvb_block_count = View->Buffer.tvb_block_count;
    /* Serialize the exact current Honeykrisp attachment set.  The bounded
     * empty-table A/B also consumed the fragment ring without a terminal, so
     * retaining it here would only confound the WDDM scene/lifetime capture. */
    resources.events = View->Events;
    for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        resources.queue_info_dva[pipe] = View->Queue.pipes[pipe].queue_info;
    }
    RtlCopyMemory(resources.stats_dva, work_stats, sizeof(work_stats));
    counter_end = runtime->SubmissionCounter +
                  (uint64_t)Submit->notification_count;
    if (runtime->ReservedCounterEnd != counter_end)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    result = agxw_submit_transaction_materialize(
        &state->SubmissionStore, Submit, Memory,
        &Backing->Bindings, &resources, Backing->Timestamps,
        Backing->SceneSlot, Transaction);
    if (result != AGXW_SUBMIT_TRANSACTION_OK) {
        runtime->ReservedToken = 0u;
        runtime->ReservedCounterEnd = 0u;
        return AgxwQueueSubmitTransactionStatus(result);
    }
    if (Transaction->materialized.counter_end != counter_end) {
        (void)agxw_submit_transaction_abort(
            &state->SubmissionStore, Transaction, false);
        runtime->ReservedToken = 0u;
        runtime->ReservedCounterEnd = 0u;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return AgxwQueueSubmitTransactionStatus(result);
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitTransactionAbortLocked(
    PAGXW_ADAPTER Adapter, struct agxw_submit_transaction *Transaction,
    BOOLEAN LiveVisibility)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    NTSTATUS status;

    if (Adapter == NULL || Transaction == NULL ||
        Transaction->reservation.queue_id == 0u ||
        Transaction->reservation.queue_id > AGXW_MAX_CONTEXTS)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = state->Queues[Transaction->reservation.queue_id - 1u];
    if (runtime == NULL ||
        runtime->QueueGeneration !=
            Transaction->reservation.queue_generation ||
        runtime->ReservedToken != Transaction->reservation.token ||
        runtime->ReservedCounterEnd == 0u)
        return STATUS_INVALID_HANDLE;
    status = AgxwQueueSubmitTransactionStatus(
        agxw_submit_transaction_abort(
            &state->SubmissionStore, Transaction,
            LiveVisibility ? true : false));
    if (NT_SUCCESS(status)) {
        runtime->ReservedToken = 0u;
        runtime->ReservedCounterEnd = 0u;
    }
    return status;
}

static PAGXW_QUEUE_RUNTIME AgxwQueueSubmitRuntimeLocked(
    _In_ PAGXW_QUEUE_BACKEND_STATE State,
    _In_ const struct agxw_submit_transaction *Transaction)
{
    PAGXW_QUEUE_RUNTIME runtime;
    uint32_t queue_id;

    if (State == NULL || Transaction == NULL)
        return NULL;
    queue_id = Transaction->reservation.queue_id;
    if (queue_id == 0u || queue_id > AGXW_MAX_CONTEXTS)
        return NULL;
    runtime = State->Queues[queue_id - 1u];
    if (runtime == NULL ||
        runtime->QueueGeneration !=
            Transaction->reservation.queue_generation ||
        runtime->ReservedToken != Transaction->reservation.token ||
        runtime->ReservedCounterEnd == 0u ||
        runtime->ReservedCounterEnd !=
            Transaction->materialized.counter_end)
        return NULL;
    return runtime;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitTransactionArmLocked(
    PAGXW_ADAPTER Adapter, struct agxw_submit_transaction *Transaction,
    uint64_t SubmissionFenceId, BOOLEAN BackingDurable,
    BOOLEAN SchedulerFenceOwned)
{
    PAGXW_QUEUE_BACKEND_STATE state;

    if (Adapter == NULL || Transaction == NULL)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || state->Poisoned ||
        AgxwQueueSubmitRuntimeLocked(state, Transaction) == NULL)
        return STATUS_INVALID_HANDLE;
    return AgxwQueueSubmitTransactionStatus(
        agxw_submit_transaction_arm(
            &state->SubmissionStore, Transaction, SubmissionFenceId,
            BackingDurable ? true : false,
            SchedulerFenceOwned ? true : false));
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitTransactionPublishLocked(
    PAGXW_ADAPTER Adapter, struct agxw_submit_transaction *Transaction,
    BOOLEAN LiveRingVisible, BOOLEAN TransportAccepted,
    BOOLEAN CompletionRouteReady)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    NTSTATUS status;

    if (Adapter == NULL || Transaction == NULL)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = AgxwQueueSubmitRuntimeLocked(state, Transaction);
    if (runtime == NULL)
        return STATUS_INVALID_HANDLE;
    status = AgxwQueueSubmitTransactionStatus(
        agxw_submit_transaction_publish(
            &state->SubmissionStore, Transaction,
            LiveRingVisible ? true : false,
            TransportAccepted ? true : false,
            CompletionRouteReady ? true : false));
    if (NT_SUCCESS(status)) {
        runtime->SubmissionCounter = runtime->ReservedCounterEnd;
        runtime->ReservedToken = 0u;
        runtime->ReservedCounterEnd = 0u;
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueSubmitTransactionFailIrreversibleLocked(
    PAGXW_ADAPTER Adapter, struct agxw_submit_transaction *Transaction,
    enum ntasi_agx_queue_fault Fault)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    int result;

    if (Adapter == NULL || Transaction == NULL ||
        Fault == NTASI_AGX_QUEUE_FAULT_NONE ||
        Transaction->state != AGXW_SUBMIT_TRANSACTION_ARMED)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = AgxwQueueSubmitRuntimeLocked(state, Transaction);
    if (runtime == NULL)
        return STATUS_INVALID_HANDLE;
    result = ntasi_agx_queue_fail(
        &state->SubmissionStore, Transaction->reservation.queue_id, Fault);
    if (result != NTASI_AGX_QUEUE_OK) {
        AGXW_QUEUE_NOTE_POISON(state, 66);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    /* Firmware may already consume the staged counters even though normal
     * ledger publication hit an internal invariant. Never reuse the range. */
    runtime->SubmissionCounter = runtime->ReservedCounterEnd;
    runtime->ReservedToken = 0u;
    runtime->ReservedCounterEnd = 0u;
    runtime->FirmwareObserved = TRUE;
    Transaction->state = AGXW_SUBMIT_TRANSACTION_PUBLISHED;
    AGXW_QUEUE_NOTE_POISON(state, 67);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueuePublicationFlushAllocationLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_heap_transaction_allocation *Allocation)
{
    PAGXW_QUEUE_HEAP_BLOCK block;

    if (Adapter == NULL || Allocation == NULL ||
        Allocation->heap_class >= NTASI_AGX_HEAP_CLASS_COUNT ||
        Allocation->allocation.block >= NTASI_AGX_HEAP_MAX_BLOCKS)
        return STATUS_INVALID_PARAMETER;
    block = &Adapter->QueueBackendState->Blocks[Allocation->heap_class]
                                                [Allocation->allocation.block];
    if (!block->Mapped || block->Backing.CpuAddress == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (block->Backing.CacheType == MmCached) {
        if (block->Backing.Mdl == NULL)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        KeFlushIoBuffers(block->Backing.Mdl, FALSE, TRUE);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueuePublicationThresholdLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_submit_transaction *Transaction,
    uint8_t **Data, SIZE_T *Size)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    struct agxw_queue_object_view view;
    NTSTATUS status;

    if (Data != NULL)
        *Data = NULL;
    if (Size != NULL)
        *Size = 0u;
    if (Adapter == NULL || Transaction == NULL || Data == NULL ||
        Size == NULL)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = AgxwQueueSubmitRuntimeLocked(state, Transaction);
    if (runtime == NULL)
        return STATUS_INVALID_HANDLE;
    status = AgxwQueueAllocationViewLocked(
        Adapter, &runtime->Transaction.allocations[1],
        AGXW_QUEUE_NO_PIPE, &view);
    if (!NT_SUCCESS(status))
        return status;
    if (view.role != AGXW_QUEUE_ROLE_THRESHOLD ||
        view.dva != runtime->Materialized.config.threshold ||
        view.size < NTASI_AGX_G14X_THRESHOLD_SIZE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    *Data = view.cpu;
    *Size = view.size;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueuePublicationBufferCounterLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_submit_transaction *Transaction,
    uint8_t **Data, SIZE_T *Size)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    const struct ntasi_agx_heap_transaction_allocation *allocation;
    struct agxw_queue_object_view view;
    NTSTATUS status;

    if (Data != NULL)
        *Data = NULL;
    if (Size != NULL)
        *Size = 0u;
    if (Adapter == NULL || Transaction == NULL || Data == NULL ||
        Size == NULL)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = AgxwQueueSubmitRuntimeLocked(state, Transaction);
    if (runtime == NULL || runtime->Transaction.allocation_count <=
            AGXW_QUEUE_OBJECT_COUNT + 1u)
        return STATUS_INVALID_HANDLE;
    allocation = &runtime->Transaction.allocations[
        AGXW_QUEUE_OBJECT_COUNT + 1u];
    status = AgxwQueueAllocationViewLocked(
        Adapter, allocation, AGXW_QUEUE_NO_PIPE, &view);
    if (!NT_SUCCESS(status))
        return status;
    if (allocation->heap_class != NTASI_AGX_HEAP_SHARED ||
        view.role != AGXW_QUEUE_BUFFER_ROLE_COUNTER ||
        view.dva != runtime->BufferMaterialized.config.counter ||
        view.size < NTASI_AGX_G14X_BUFFER_COUNTER_SIZE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    *Data = view.cpu;
    *Size = view.size;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueuePublicationBufferCounterFlushLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_submit_transaction *Transaction)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    NTSTATUS status;

    if (Adapter == NULL || Transaction == NULL)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = AgxwQueueSubmitRuntimeLocked(state, Transaction);
    if (runtime == NULL || runtime->Transaction.allocation_count <=
            AGXW_QUEUE_OBJECT_COUNT + 1u)
        return STATUS_INVALID_HANDLE;
    status = AgxwQueuePublicationFlushAllocationLocked(
        Adapter, &runtime->Transaction.allocations[
            AGXW_QUEUE_OBJECT_COUNT + 1u]);
    if (NT_SUCCESS(status))
        KeMemoryBarrier();
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwQueuePublicationBoundaryLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_submit_transaction *Transaction,
    enum ntasi_agx_publication_boundary Boundary,
    uint8_t PipeMask)
{
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_RUNTIME runtime;
    PAGXW_INITDATA_ALLOCATION channel;
    uint32_t pipe;
    NTSTATUS status;

    if (Adapter == NULL || Transaction == NULL || PipeMask == 0u ||
        (PipeMask & ~NTASI_AGX_QUEUE_PIPE_ALL_BITS) != 0u)
        return STATUS_INVALID_PARAMETER;
    state = Adapter->QueueBackendState;
    if (state == NULL || state->Poisoned)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = AgxwQueueSubmitRuntimeLocked(state, Transaction);
    if (runtime == NULL)
        return STATUS_INVALID_HANDLE;
    switch (Boundary) {
    case NTASI_AGX_PUBLICATION_FLUSH_QUEUE_RINGS:
    case NTASI_AGX_PUBLICATION_FLUSH_QUEUE_STATES:
        for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
            uint32_t allocation_index;

            if ((PipeMask & (1u << pipe)) == 0u)
                continue;
            allocation_index = 4u + pipe * 4u +
                (Boundary == NTASI_AGX_PUBLICATION_FLUSH_QUEUE_RINGS ?
                     2u : 1u);
            status = AgxwQueuePublicationFlushAllocationLocked(
                Adapter,
                &runtime->Transaction.allocations[allocation_index]);
            if (!NT_SUCCESS(status))
                return status;
        }
        return STATUS_SUCCESS;
    case NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_RINGS:
        channel = &Adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
        break;
    case NTASI_AGX_PUBLICATION_FLUSH_CHANNEL_STATES:
        channel = &Adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
        break;
    case NTASI_AGX_PUBLICATION_RELEASE_BARRIER:
        KeMemoryBarrier();
        return STATUS_SUCCESS;
    default:
        return STATUS_INVALID_PARAMETER;
    }
    if (!channel->PrimaryMapped || channel->Backing.CpuAddress == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (channel->Backing.CacheType == MmCached) {
        if (channel->Backing.Mdl == NULL)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        KeFlushIoBuffers(channel->Backing.Mdl, FALSE, TRUE);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueVmHeapDestroyLocked(PAGXW_DEVICE Device)
{
    PAGXW_ADAPTER adapter;
    PAGXW_QUEUE_BACKEND_STATE state;
    PAGXW_QUEUE_VM_HEAP_RUNTIME runtime;
    PAGXW_DEVICE replacement = NULL;
    ULONG observed_aliases = 0u;
    uint32_t vm_id;
    uint32_t heap_class;
    uint32_t block_index;

    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->Adapter == NULL || Device->VmId == 0u ||
        Device->VmId >= AGXW_VM_CONTEXT_COUNT ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    adapter = Device->Adapter;
    state = adapter->QueueBackendState;
    if (state == NULL)
        return STATUS_SUCCESS;
    runtime = state->VmHeaps[Device->VmId];
    if (runtime == NULL)
        return STATUS_SUCCESS;
    if (runtime->Adapter != adapter || runtime->Device == NULL ||
        runtime->AliasCount == 0u ||
        runtime->Device->Magic != AGXW_DEVICE_MAGIC ||
        runtime->Device->Adapter != adapter ||
        runtime->KmdProcess != Device->KmdProcess ||
        runtime->Pasid != Device->Pasid)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        PAGXW_DEVICE candidate;

        if (state->VmHeaps[vm_id] != runtime)
            continue;
        observed_aliases++;
        if (vm_id == Device->VmId)
            continue;
        candidate = adapter->UserDevices[vm_id];
        if (candidate == NULL || candidate->Magic != AGXW_DEVICE_MAGIC ||
            candidate->Adapter != adapter || candidate->SystemDevice ||
            candidate->KmdProcess != Device->KmdProcess ||
            candidate->Pasid != Device->Pasid)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (replacement == NULL)
            replacement = candidate;
    }
    if (observed_aliases != runtime->AliasCount ||
        (replacement == NULL && runtime->AliasCount != 1u) ||
        (replacement != NULL && runtime->AliasCount <= 1u))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    /* Detaching one hRTDevice must not tear down the process heap used by a
     * sibling logical device. The process identity is stable across temporary
     * old/new root generations, so the representative may belong to either. */
    if (replacement != NULL) {
        state->VmHeaps[Device->VmId] = NULL;
        runtime->AliasCount--;
        if (runtime->Device == Device)
            runtime->Device = replacement;
        return STATUS_SUCCESS;
    }
    for (heap_class = 0u; heap_class < NTASI_AGX_VM_HEAP_CLASS_COUNT;
         heap_class++) {
        if (runtime->Set.heaps[heap_class].active_count != 0u)
            return STATUS_DEVICE_BUSY;
    }
    for (heap_class = NTASI_AGX_VM_HEAP_CLASS_COUNT; heap_class != 0u;
         heap_class--) {
        for (block_index = NTASI_AGX_HEAP_MAX_BLOCKS; block_index != 0u;
             block_index--) {
            PAGXW_QUEUE_VM_HEAP_BLOCK block =
                &runtime->Blocks[heap_class - 1u][block_index - 1u];
            const struct ntasi_agx_uat_prot *protection;
            NTSTATUS status;

            if (!block->Mapped)
                continue;
            protection = AgxwQueueVmHeapProtection(
                runtime->Set.info[heap_class - 1u].access);
            status = protection != NULL
                         ? AgxwQueueVmHeapBlockUnmapAllGenerationsLocked(
                               runtime, block, protection)
                         : STATUS_DEVICE_CONFIGURATION_ERROR;
            if (!NT_SUCCESS(status)) {
                AGXW_QUEUE_NOTE_POISON(runtime, 68);
                AGXW_QUEUE_NOTE_POISON(state, 69);
                return status;
            }
            block->Mapped = FALSE;
            block->Dva = 0u;
            AgxwQueuePagesRelease(adapter, &block->Backing);
        }
    }
    state->VmHeaps[Device->VmId] = NULL;
    runtime->AliasCount = 0u;
    runtime->Device = NULL;
    runtime->Adapter = NULL;
    runtime->KmdProcess = NULL;
    RtlZeroMemory(runtime, sizeof(*runtime));
    ExFreePoolWithTag(runtime, AGXW_QUEUE_VM_HEAP_TAG);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwQueueMarkFirmwareObserved(
    PAGXW_ADAPTER Adapter, uint32_t ContextId, uint32_t QueueGeneration)
{
    PAGXW_QUEUE_RUNTIME runtime;

    if (Adapter == NULL || Adapter->QueueBackendState == NULL ||
        ContextId == 0u || ContextId > AGXW_MAX_CONTEXTS ||
        QueueGeneration == 0u)
        return STATUS_INVALID_PARAMETER;
    if (Adapter->QueueBackendState->Poisoned ||
        InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    runtime = Adapter->QueueBackendState->Queues[ContextId - 1u];
    if (runtime == NULL || !runtime->Published || !runtime->LedgerCreated ||
        runtime->QueueGeneration != QueueGeneration)
        return STATUS_INVALID_HANDLE;
    runtime->FirmwareObserved = TRUE;
    if (Adapter->QueueBackendState->Events != NULL)
        Adapter->QueueBackendState->Events->FirmwareObserved = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwQueueNoteFirmwarePowerOffLocked(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || Adapter->QueueBackendState == NULL ||
        Adapter->HeapSetState == NULL)
        return;
    (VOID)agxw_powered_queue_drain_all(
        &Adapter->QueueBackendState->PoweredQueues,
        Adapter->HeapSetState, false);
}
