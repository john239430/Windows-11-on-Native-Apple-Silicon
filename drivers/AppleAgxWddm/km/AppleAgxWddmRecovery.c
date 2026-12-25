/* SPDX-License-Identifier: MIT */
/*
 * WDDM adapter for Asahi's firmware Fault/Timeout halt-resume handshake.
 *
 * The state machine is shared with AppleAgxGpu and source-pinned to Linux
 * Asahi's GpuManager::recover(). This file supplies only Windows cache
 * maintenance and timing around the retained FW_STATUS allocation. It never
 * allocates, changes a queue ledger, stops ASC, or power-cycles SGX.
 */

#include "AppleAgxWddm.h"

#define AGXW_RECOVERY_STALL_US 1u

static volatile struct ntasi_agx_initdata_fw_status *
AgxwRecoveryFwStatus(
    PAGXW_ADAPTER Adapter,
    PAGXW_INITDATA_ALLOCATION *OutRecord)
{
    PAGXW_INITDATA_ALLOCATION record;

    if (Adapter == NULL || !Adapter->InitdataGraphReady ||
        !Adapter->InitdataPublished ||
        Adapter->InitdataAllocationCount <=
            NTASI_AGX_INITDATA_ALLOC_FW_STATUS)
        return NULL;
    record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_FW_STATUS];
    if (!record->PrimaryMapped || record->Backing.CpuAddress == NULL ||
        record->Backing.Mdl == NULL ||
        record->Backing.Size <
            sizeof(struct ntasi_agx_initdata_fw_status))
        return NULL;
    if (OutRecord != NULL)
        *OutRecord = record;
    return (volatile struct ntasi_agx_initdata_fw_status *)
        record->Backing.CpuAddress;
}

static VOID AgxwRecoveryInvalidate(PAGXW_INITDATA_ALLOCATION Record)
{
    if (Record->Backing.CacheType == MmCached)
        KeFlushIoBuffers(Record->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
}

static VOID AgxwRecoveryFlush(PAGXW_INITDATA_ALLOCATION Record)
{
    KeMemoryBarrier();
    if (Record->Backing.CacheType == MmCached)
        KeFlushIoBuffers(Record->Backing.Mdl, FALSE, TRUE);
}

static VOID AgxwRecoveryClearPendingStamps(PAGXW_ADAPTER Adapter)
{
    PAGXW_INITDATA_ALLOCATION globals;
    BOOLEAN g13;

    if (Adapter == NULL || !Adapter->InitdataGraphReady ||
        !Adapter->InitdataPublished ||
        Adapter->InitdataAllocationCount <= NTASI_AGX_INITDATA_ALLOC_GLOBALS)
        return;
    globals = &Adapter->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS];
    if (!globals->PrimaryMapped || globals->Backing.CpuAddress == NULL ||
        globals->Backing.Mdl == NULL)
        return;
    g13 = Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION;
    if (ntasi_agx_initdata_clear_pending_stamps(
            g13 != FALSE, globals->Backing.CpuAddress,
            globals->Backing.Size) == NTASI_AGX_INITDATA_G14X_V13_5_OK) {
        AgxwRecoveryFlush(globals);
    }
}

_Use_decl_annotations_
BOOLEAN AgxwRecoveryIsFirmwareHalted(PAGXW_ADAPTER Adapter)
{
    PAGXW_INITDATA_ALLOCATION record = NULL;
    volatile struct ntasi_agx_initdata_fw_status *fw_status;

    fw_status = AgxwRecoveryFwStatus(Adapter, &record);
    if (fw_status == NULL)
        return TRUE;
    AgxwRecoveryInvalidate(record);
    return fw_status->halted != 0u ? TRUE : FALSE;
}

_Use_decl_annotations_
NTSTATUS AgxwRecoveryHaltResume(
    PAGXW_ADAPTER Adapter,
    AGXW_RECOVERY_HALTED_CALLBACK HaltedCallback,
    PVOID HaltedContext,
    PAGXW_RECOVERY_REPORT Report)
{
    struct ntasi_agx_recovery recovery;
    PAGXW_INITDATA_ALLOCATION record = NULL;
    volatile struct ntasi_agx_initdata_fw_status *fw_status;
    NTSTATUS boundary_status = HaltedCallback != NULL ?
        STATUS_NOT_FOUND : STATUS_SUCCESS;
    uint32_t guard;

    if (Report != NULL) {
        RtlZeroMemory(Report, sizeof(*Report));
        Report->BoundaryStatus = boundary_status;
    }
    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    fw_status = AgxwRecoveryFwStatus(Adapter, &record);
    if (fw_status == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (ntasi_agx_recovery_begin_halt_resume(
            &recovery, NTASI_AGX_RECOVERY_HALT_POLL_LIMIT_1US) !=
        NTASI_AGX_RECOVERY_OK)
        return STATUS_INTERNAL_ERROR;

    for (guard = 0u;
         guard <= NTASI_AGX_RECOVERY_HALT_POLL_LIMIT_1US + 8u;
         guard++) {
        enum ntasi_agx_recovery_action action;
        uint64_t halt_count;
        uint32_t halted;
        BOOLEAN performed = TRUE;

        AgxwRecoveryInvalidate(record);
        halt_count = fw_status->halt_count;
        halted = fw_status->halted;
        if (ntasi_agx_recovery_step(
                &recovery, halt_count, halted, &action) !=
            NTASI_AGX_RECOVERY_OK)
            return STATUS_INTERNAL_ERROR;
        if (action == NTASI_AGX_RECOVERY_ACTION_NONE)
            break;

        switch (action) {
        case NTASI_AGX_RECOVERY_ACTION_POLL_HALTED:
            KeStallExecutionProcessor(AGXW_RECOVERY_STALL_US);
            break;
        case NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED:
            /* This action is the sole trustworthy no-DMA boundary available
             * without stopping ASC: the core authorized it only from a fresh
             * cache-invalidated halted!=0 observation.  Let the coordinator
             * abandon old host ownership while firmware is still halted,
             * before publishing either ordered recovery write.  Reporting a
             * callback failure as a failed CLEAR action preserves the core's
             * fail-closed rule: halted remains set and resume is never sent. */
            if (HaltedCallback != NULL) {
                boundary_status = HaltedCallback(
                    Adapter, HaltedContext);
                if (!NT_SUCCESS(boundary_status)) {
                    performed = FALSE;
                    break;
                }
            }
            /* Match Linux Asahi GpuManager::mark_pending_events(): clear
             * Globals.pending_stamps while firmware is still halted before
             * publishing halted=0 / resume=1. */
            AgxwRecoveryClearPendingStamps(Adapter);
            fw_status->halted = 0u;
            AgxwRecoveryFlush(record);
            /* The AP has published halted=0.  The callback's proof must not
             * remain usable by any concurrent cleanup path while SET_RESUME
             * is still pending. */
            (void)InterlockedExchange(
                &Adapter->TdrFirmwareHalted, 0);
            break;
        case NTASI_AGX_RECOVERY_ACTION_SET_RESUME:
            fw_status->resume = 1u;
            AgxwRecoveryFlush(record);
            break;
        default:
            performed = FALSE;
            break;
        }
        if (ntasi_agx_recovery_ack(
                &recovery, action, performed != FALSE) !=
            NTASI_AGX_RECOVERY_OK)
            return STATUS_INTERNAL_ERROR;
        if (!performed)
            break;
    }

    if (Report != NULL) {
        Report->HaltCountAtEntry = recovery.halt_count_at_entry;
        Report->HaltCountAtExit = recovery.halt_count_at_exit;
        Report->HaltedAtEntry = recovery.halted_at_entry;
        Report->PollCount = recovery.poll_count;
        Report->BoundaryStatus = boundary_status;
        Report->Succeeded =
            ntasi_agx_recovery_succeeded(&recovery) ? TRUE : FALSE;
    }
    if (!ntasi_agx_recovery_complete(&recovery))
        return STATUS_INTERNAL_ERROR;
    return ntasi_agx_recovery_succeeded(&recovery)
               ? STATUS_SUCCESS
               : STATUS_DEVICE_HARDWARE_ERROR;
}
