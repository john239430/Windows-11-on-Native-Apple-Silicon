/* SPDX-License-Identifier: MIT */
#ifndef APPLE_AGX_WDDM_SUBMIT_INTERNAL_H
#define APPLE_AGX_WDDM_SUBMIT_INTERNAL_H

/*
 * DxgkDdiSubmitCommandVirtual -- first truthful WDDM execution boundary.
 *
 * DeviceLock is deliberately held from context resolution through UAT walk
 * and submit planning.  It is the sole VM/queue lock today, so BuildPaging-
 * Buffer cannot replace a leaf while this file copies the GPU-VA command.
 * Compute and render submissions use persistent per-VM submission memory and
 * the proven queue/channel publication coordinator. Render additionally owns
 * the queue-persistent Buffer/TVB scene and TPC generations until completion.
 * DXGKDDI_SUBMITCOMMANDVIRTUAL permits only STATUS_SUCCESS or
 * STATUS_INVALID_PARAMETER. Pre-publication refusals are normalized to
 * INVALID_PARAMETER; accepted or uncertain transport is durably represented
 * by a completion owner and returns SUCCESS so dxgkrnl can observe the later
 * DMA_COMPLETED or GPU-MMU page-fault notification.
 */

#include "AppleAgxWddm.h"
#include "agxw_agx3_boot.h"

#include "agx_buffer_backing.h"
#include "agx_notifier_threshold.h"
#include "agx_publication_coordinator.h"
#include "agxw_scheduler_notification.h"
#include "agx_submission_memory.h"
#include "agx_transport_commit.h"
#include "agxw_dma_copy.h"
#include "agxw_submit.h"

#define AGXW_SUBMIT_FENCE_QUEUE_TAG 'FSGA'
#define AGXW_SUBMIT_PREEMPT_HOLD_TAG 'HSGA'
#define AGXW_SUBMIT_PREEMPT_HOLD_CAPACITY 256u
#define AGXW_SUBMIT_PHYSICAL_ADDRESS_LIMIT (UINT64_C(1) << 48)
#define AGXW_SUBMIT_ASC_RETRY_BUDGET_100NS (200ull * 10ull * 1000ull)
#define AGXW_SUBMIT_ASC_RETRY_DELAY_100NS (1ll * 10ll * 1000ll)
/*
 * Hardware A/B for the first non-progress point measured on .244.  The
 * firmware consumed {InitBuffer, RunVertex}, but neither vertex timestamp nor
 * the private vertex stamp changed; fragment then waited forever on that
 * missing stamp.  Suppress InitBuffer in both the pre-reservation prediction
 * and the final memory plan so the ring topology remains internally exact.
 * .245 used this compile-time switch to distinguish InitBuffer from
 * StartVertex without adding a runtime escape.  It still hung after consuming
 * RunVertex, so production restores the required InitBuffer command.
 */
#define AGXW_DEBUG_SUPPRESS_INIT_BUFFER 0
/* m1n1 kboot_gpu.c pins nclusters=2 for T6020; agx_initdata.h documents
 * why this is the G14X selector for every M2 Pro bin. */
#define AGXW_T6020_CLUSTER_COUNT 2u
/* Mesa's AGX genxml defines one hardware Scissor descriptor as 16 bytes.
 * The UAPI publishes only the array base, not its allocation extent. */
#define AGXW_SUBMIT_SCISSOR_DESCRIPTOR_SIZE 16u
/* Mesa's AGX genxml explicitly says Depth Bias is an unpadded 12-byte
 * descriptor. The render UAPI likewise carries only the array base. */
#define AGXW_SUBMIT_DEPTH_BIAS_DESCRIPTOR_SIZE 12u

typedef struct _AGXW_SUBMIT_PUBLICATION {
    PAGXW_ADAPTER Adapter;
    struct agxw_submit_transaction *Submit;
    struct ntasi_agx_submission_ring_live Rings;
    struct ntasi_agx_pipe_channel_live
        Channels[NTASI_AGX_QUEUE_PIPE_COUNT];
    struct ntasi_agx_run_cmdqueue_publication
        Publications[NTASI_AGX_QUEUE_PIPE_COUNT];
    struct ntasi_agx_publication_owner_live Owner;
    struct ntasi_agx_publication_coordinator_transaction Coordinator;
    struct ntasi_agx_publication_coordinator_transaction CoordinatorScratch;
    struct ntasi_agx_transport_identity TransportIdentity;
    struct ntasi_agx_transport_transaction Transport;
    struct ntasi_agx_buffer_counter_txn BufferCounter;
    struct ntasi_agx_notifier_threshold_txn Threshold;
    uint8_t *BufferCounterData;
    SIZE_T BufferCounterSize;
    uint8_t *ThresholdData;
    SIZE_T ThresholdSize;
    uint8_t Priority;
    BOOLEAN Prepared;
    BOOLEAN Staged;
    BOOLEAN BufferCounterStaged;
    BOOLEAN BufferCounterCommitted;
    BOOLEAN ThresholdRaised;
    BOOLEAN TransportPrepared;
    BOOLEAN Consumed;
} AGXW_SUBMIT_PUBLICATION, *PAGXW_SUBMIT_PUBLICATION;

typedef struct _AGXW_SUBMIT_READ_CONTEXT {
    PAGXW_ADAPTER Adapter;
    uint32_t VmId;
    BOOLEAN PhysicalCoherent;
} AGXW_SUBMIT_READ_CONTEXT, *PAGXW_SUBMIT_READ_CONTEXT;

typedef struct _AGXW_SUBMIT_RESOLUTION_EPOCH {
    struct agxw_submit_resolution_cache Cache;
    struct ntasi_agx_uat_walk_cache WalkCache;
} AGXW_SUBMIT_RESOLUTION_EPOCH, *PAGXW_SUBMIT_RESOLUTION_EPOCH;

typedef struct _AGXW_FENCE_DEPENDENCY_SUBMIT {
    LIST_ENTRY AdapterLink;
    struct _AGXW_FENCE_DEPENDENCY_SUBMIT *ContextNext;
    PAGXW_CONTEXT Context;
    DXGKARG_SUBMITCOMMANDVIRTUAL Submit;
    LONG ProbeGeneration;
    ULONG AdmissionEpoch;
    UCHAR PrivateData[1];
} AGXW_FENCE_DEPENDENCY_SUBMIT, *PAGXW_FENCE_DEPENDENCY_SUBMIT;

typedef struct _AGXW_PREEMPT_HELD_SUBMIT {
    LIST_ENTRY AdapterLink;
    DXGKARG_SUBMITCOMMANDVIRTUAL Submit;
    ULONG AdmissionEpoch;
    UCHAR PrivateData[1];
} AGXW_PREEMPT_HELD_SUBMIT, *PAGXW_PREEMPT_HELD_SUBMIT;

typedef struct _AGXW_SUBMIT_FENCE_READ_CONTEXT {
    PAGXW_ADAPTER Adapter;
    AGXW_SUBMIT_READ_CONTEXT Physical;
    struct agxw_dma_copy_source Source;
} AGXW_SUBMIT_FENCE_READ_CONTEXT, *PAGXW_SUBMIT_FENCE_READ_CONTEXT;

enum agxw_submit_shadow_action {
    AGXW_SUBMIT_SHADOW_SYNC_TO_GPU = 0,
    AGXW_SUBMIT_SHADOW_MARK_GPU_DIRTY = 1,
};

struct agxw_submit_shadow_perf {
    uint64_t pages;
    uint64_t shadow_pages;
    uint64_t direct_pages;
    uint64_t unmapped_pages;
    uint64_t writeback_pages;
    uint64_t write_combined_pages;
    uint64_t backing_signature_a;
    uint64_t backing_signature_b;
};

/* Observation-only signatures. Two independent accumulators make an
 * accidental match vanishingly unlikely without storing 256 ranges and every
 * resolved page for each of 64 VMs in the adapter. No correctness or cache
 * decision consumes these values. */
static __forceinline uint64_t AgxwSubmitSignatureMix(uint64_t Value)
{
    Value ^= Value >> 30;
    Value *= UINT64_C(0xbf58476d1ce4e5b9);
    Value ^= Value >> 27;
    Value *= UINT64_C(0x94d049bb133111eb);
    return Value ^ (Value >> 31);
}

static __forceinline VOID AgxwSubmitSignatureAdd(
    uint64_t *SignatureA, uint64_t *SignatureB,
    uint64_t First, uint64_t Second)
{
    *SignatureA = AgxwSubmitSignatureMix(
        *SignatureA ^ First ^ UINT64_C(0x9e3779b97f4a7c15));
    *SignatureB = AgxwSubmitSignatureMix(
        *SignatureB + Second + UINT64_C(0xd1b54a32d192ed03));
}

static inline VOID AgxwSubmitPerfMaximum64(
    _Inout_ volatile LONG64 *Target, uint64_t Value)
{
    LONG64 previous;

    if (Target == NULL || Value > (uint64_t)MAXLONGLONG)
        return;
    for (;;) {
        previous = InterlockedCompareExchange64(Target, 0, 0);
        if ((uint64_t)previous >= Value ||
            InterlockedCompareExchange64(
                Target, (LONG64)Value, previous) == previous) {
            return;
        }
    }
}

static __forceinline VOID AgxwSubmitPerfPublishInterval(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_perf_interval *Interval)
{
    if (Adapter == NULL || Interval == NULL ||
        Interval->phase >= AGXW_SUBMIT_PERF_PHASE_COUNT ||
        Interval->ticks > (uint64_t)MAXLONGLONG) {
        return;
    }
    if (Interval->first_sample != 0u) {
        (VOID)InterlockedIncrement64(
            &Adapter->SubmitPerfPhaseCalls[Interval->phase]);
    }
    (VOID)InterlockedExchangeAdd64(
        &Adapter->SubmitPerfPhaseTicks[Interval->phase],
        (LONG64)Interval->ticks);
}

static __forceinline LARGE_INTEGER AgxwSubmitPerfTransition(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_perf_scope *Scope,
    uint32_t NextPhase)
{
    struct agxw_perf_interval interval;
    LARGE_INTEGER now;

    now.QuadPart = 0;
    if (Adapter == NULL || Scope == NULL || Scope->active == 0u)
        return now;
    now = KeQueryPerformanceCounter(NULL);
    if (now.QuadPart >= 0 &&
        agxw_perf_scope_transition(
            Scope, (uint64_t)now.QuadPart, NextPhase, &interval) == 0) {
        AgxwSubmitPerfPublishInterval(Adapter, &interval);
    }
    return now;
}

static __forceinline LARGE_INTEGER AgxwSubmitPerfFinish(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_perf_scope *Scope)
{
    struct agxw_perf_interval interval;
    LARGE_INTEGER now;

    now.QuadPart = 0;
    if (Adapter == NULL || Scope == NULL || Scope->active == 0u)
        return now;
    now = KeQueryPerformanceCounter(NULL);
    if (now.QuadPart >= 0 &&
        agxw_perf_scope_finish(
            Scope, (uint64_t)now.QuadPart, &interval) == 0) {
        AgxwSubmitPerfPublishInterval(Adapter, &interval);
    }
    return now;
}

static inline uint64_t AgxwSubmitMaterializeClock(void *Context)
{
    LARGE_INTEGER now;

    UNREFERENCED_PARAMETER(Context);
    now = KeQueryPerformanceCounter(NULL);
    return now.QuadPart >= 0 ? (uint64_t)now.QuadPart : 0u;
}

static __forceinline VOID AgxwSubmitPerfAdd64(
    _Inout_ volatile LONG64 *Target, uint64_t Value)
{
    if (Target != NULL && Value <= (uint64_t)MAXLONGLONG)
        (VOID)InterlockedExchangeAdd64(Target, (LONG64)Value);
}


/* Internal cross-TU submit prototypes */
ULONG_PTR AgxwSubmitDrainCpuWriteBuffersIpi(ULONG_PTR Context);
NTSTATUS AgxwSubmitPublicationPrepareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _Inout_ struct agxw_submit_transaction *Transaction,
    UINT OwnerSlot,
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime);
NTSTATUS AgxwSubmitPublicationRollbackLocked(
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime);
NTSTATUS AgxwSubmitPublicationTransportOnceLocked(
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime,
    _Out_ BOOLEAN *Irreversible,
    _Out_ BOOLEAN *Committed);
NTSTATUS AgxwSubmitPublicationConsumeLocked(
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime);
BOOLEAN AgxwSubmitCddIpiDrainEnabled(PAGXW_ADAPTER Adapter);
int AgxwSubmitReadPhysical(
    void *Context, uint64_t PhysicalAddress, void *Destination, size_t Size);
int AgxwSubmitRead64(
    void *Context, uint64_t PhysicalAddress, uint64_t *Value);
NTSTATUS AgxwSubmitDmaStatus(int Result);
int AgxwSubmitG17Read64(
    void *Context, uint64_t PhysicalAddress, uint64_t *Value);
NTSTATUS AgxwSubmitG17Locked(
    PAGXW_ADAPTER Adapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    uint8_t *Cmdbuf, SIZE_T CmdbufCapacity, uint32_t *DiagVmId,
    BOOLEAN *ArmPoll, BOOLEAN *WakeTaWatch);
NTSTATUS AgxwSubmitArgumentsValidate(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit);
BOOLEAN AgxwSubmitPlanContainsRender(
    const struct ntasi_agx_submit_plan *Plan);
VOID AgxwSubmitDelayCounted(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ PLARGE_INTEGER Delay,
    _Inout_ volatile LONG64 *Ticks, _Inout_ volatile LONG64 *Sleeps,
    _In_opt_ PKEVENT Event);
VOID AgxwSubmitNotePoison(PAGXW_ADAPTER Adapter, LONG Site);
VOID AgxwSubmitDiagStore64(
    _Out_ volatile LONG *Low, _Out_ volatile LONG *High, uint64_t Value);
VOID AgxwSubmitDiagDdiEnter(
    _Inout_opt_ PAGXW_ADAPTER Adapter,
    _In_opt_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit);
VOID AgxwSubmitDiagDdiFinish(
    _Inout_opt_ PAGXW_ADAPTER Adapter,
    _In_opt_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    uint32_t VmId, uint32_t OwnerPid, uint64_t PlanVa,
    LONG Stage, NTSTATUS Status);
VOID AgxwSubmitDiagCaptureDmaPathLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t DmaVa);
VOID AgxwSubmitDiagCapturePlanLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan);
VOID AgxwSubmitDiagCaptureComputeMaterializedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _In_ const struct agxw_submit_transaction *Transaction);
NTSTATUS AgxwSubmitApplyShadowRangePolicyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    BOOLEAN SkipUnmapped,
    _Inout_opt_ uint64_t *UnmappedPages,
    _Inout_opt_ struct agxw_submit_shadow_perf *Perf,
    _Inout_opt_ PAGXW_DIRECT_FLUSH_RUN FlushRun);
NTSTATUS AgxwSubmitApplyShadowRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action);
NTSTATUS AgxwSubmitSyncPlanForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ LONG *FailureStage, _Out_ uint64_t *FailureVa);
NTSTATUS AgxwSubmitSyncComputeExecutablesLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ uint64_t *FailureVa);
NTSTATUS AgxwSubmitSyncRenderMetaExecutablesLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_opt_ LONG *FailureStage, _Out_opt_ uint64_t *FailureVa);
NTSTATUS AgxwSubmitResolutionBeginLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_DEVICE Device,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_opt_ struct agxw_submit_resolution_storage *Storage,
    _Out_ PAGXW_SUBMIT_RESOLUTION_EPOCH Epoch);
VOID AgxwSubmitResolutionEndLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_RESOLUTION_EPOCH Epoch);
NTSTATUS AgxwSubmitRetainAttachmentsWritebackLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_DEVICE Device,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache);
NTSTATUS AgxwSubmitRetainPrimaryWritesV6Locked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_DEVICE Device,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct agxw_submit_private *Private,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache);
NTSTATUS AgxwSubmitSyncDeclaredReadSetLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct agxw_submit_private *Private,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _Out_ BOOLEAN *AllPagesMapped);
NTSTATUS AgxwSubmitRetainDeclaredReadSetLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DEVICE Device,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct agxw_submit_private *Private,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache);
VOID AgxwSubmitCountAttachmentWriteSet(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_submit_plan *Plan);
VOID AgxwSubmitDiagCaptureRenderMaterializedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ const struct agxw_submit_transaction *Transaction,
    uint64_t SchedulerFence, uint32_t InitPredictionValid,
    uint32_t InitPredicted, uint64_t ActualInitMask);
NTSTATUS AgxwSubmitScenesRollbackLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _Inout_updates_(NTASI_AGX_SUBMIT_MAX_HW_COMMANDS)
        uint32_t SceneSlot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    _Inout_ uint64_t *SceneMask,
    _Inout_ uint64_t *RebindMask);

#endif /* APPLE_AGX_WDDM_SUBMIT_INTERNAL_H */
