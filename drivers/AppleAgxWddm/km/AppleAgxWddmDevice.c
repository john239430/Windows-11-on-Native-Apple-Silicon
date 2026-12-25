/* SPDX-License-Identifier: MIT */
/*
 * DxgkDdiCreateDevice / DestroyDevice.
 *
 * This is the first honest WDDM-to-UAT lifetime path: a driver handle is not
 * returned until the backend owns a real TTBR0 root and has published its
 * ASID. The NT allocator/TTBAT/TLBI backend is wired; it remains fail-closed
 * until FULL startup supplies live handoff mappings and context-0's inherited
 * TTBR1. Caps-probe remains unable to call this.
 */

#include "AppleAgxWddm.h"

#define AGXW_DEVICE_POOL_TAG 'DWGA'
/* DestroyDevice's unlocked pre-drain of the departing VM's G17 work. It
 * outlasts the firmware's own progress watchdog (DM2 compute ~16 s, DM0/DM1
 * ~17.6 s, agxw_g15_boot.c), which turns a genuinely hung command into a
 * Phase 1 halt that the service path recovers in place, context only. The
 * wait runs with DeviceLock released, so every other process keeps
 * submitting; AgxwG17rVmDestroy's locked tail is short. */
#define AGXW_DESTROY_PREDRAIN_MS 20000ULL

static BOOLEAN AgxwDeviceAdapterReady(const PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL && !Adapter->Stopping && Adapter->Started &&
           Adapter->HardwarePrepared &&
           Adapter->FirmwareBooted &&
           (Adapter->HardwareState.started != 0u ||
            AgxwUsesAgx3Backend(Adapter)) &&
           Adapter->StartPolicy.create_devices != 0u && Adapter->Uat != NULL;
}

static VOID AgxwDeviceLock(_In_ PAGXW_ADAPTER Adapter)
{
    /* Push locks require a critical region. Unlike FAST_MUTEX this does not
     * raise to APC_LEVEL, so future UAT page-table allocation stays within the
     * CreateDevice PASSIVE_LEVEL contract. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
}

static VOID AgxwDeviceUnlock(_In_ PAGXW_ADAPTER Adapter)
{
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
}

static VOID AgxwTraceCreateDevice(
    _In_opt_ PAGXW_ADAPTER Adapter, UINT32 Detail, NTSTATUS Status,
    _In_opt_ const DXGKARG_CREATEDEVICE *Args)
{
    enum agxw_diagnostics_persistence_reason reason =
        NT_SUCCESS(Status) ? AGXW_DIAG_PERSIST_SUCCESS
                           : AGXW_DIAG_PERSIST_FAILURE;

    if (Adapter != NULL) {
        /* G15H: every call and the newest refusal, whatever the persistence
         * policy lets the admission trace keep. */
        if (Status == STATUS_PENDING && Detail == 0u) {
            (VOID)InterlockedIncrement(&Adapter->DeviceCreateCalls);
        } else if (!NT_SUCCESS(Status)) {
            (VOID)InterlockedIncrement(&Adapter->DeviceCreateFailures);
            (VOID)InterlockedExchange(&Adapter->DeviceCreateLastFailDetail,
                                      (LONG)Detail);
            (VOID)InterlockedExchange(&Adapter->DeviceCreateLastFailStatus,
                                      (LONG)Status);
            (VOID)InterlockedExchange64(&Adapter->DeviceCreateLastFailTime,
                                        (LONG64)KeQueryInterruptTime());
            AgxwG17RenderNoteDeviceDdi(Adapter);
        } else if (NT_SUCCESS(Status)) {
            (VOID)InterlockedExchange64(&Adapter->DeviceCreateLastOkTime,
                                        (LONG64)KeQueryInterruptTime());
        }
    }
    AgxwWriteAdmissionTrace(
        Adapter,
        AGXW_ADMISSION_CREATE_DEVICE, Detail, Status,
        Args != NULL ? Args->Flags.Value : UINT32_MAX,
        Args != NULL ? Args->Pasid : UINT32_MAX,
        Args != NULL && Args->hKmdProcess != NULL ? 1u : 0u,
        reason);
}

static NTSTATUS AgxwVmStatusToNtStatus(int status, int32_t backend_status)
{
    switch (status) {
    case AGXW_VM_OK:
        return STATUS_SUCCESS;
    case AGXW_VM_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_VM_ERR_BACKEND_UNAVAILABLE:
        return STATUS_NOT_SUPPORTED;
    case AGXW_VM_ERR_CAPACITY:
        return STATUS_INSUFFICIENT_RESOURCES;
    case AGXW_VM_ERR_NOT_FOUND:
        return STATUS_INVALID_HANDLE;
    case AGXW_VM_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    case AGXW_VM_ERR_BACKEND:
        /* Backends return an NTSTATUS unchanged. A positive non-zero value is
         * not a failing NTSTATUS and must never accidentally become success. */
        if (!NT_SUCCESS((NTSTATUS)backend_status)) {
            return (NTSTATUS)backend_status;
        }
        return STATUS_UNSUCCESSFUL;
    case AGXW_VM_ERR_STATE:
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

static VOID AgxwTraceDestroyDeviceResult(
    PAGXW_ADAPTER Adapter, UINT32 Detail, int VmResult,
    int32_t BackendStatus, NTSTATUS Status)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->DeviceDestroyLastDetail, (LONG)Detail);
    (VOID)InterlockedExchange(
        &Adapter->DeviceDestroyLastVmResult, (LONG)VmResult);
    (VOID)InterlockedExchange(
        &Adapter->DeviceDestroyLastBackendStatus, (LONG)BackendStatus);
    (VOID)InterlockedExchange(
        &Adapter->DeviceDestroyLastStatus, (LONG)Status);
    (VOID)InterlockedExchange64(&Adapter->DeviceDestroyLastExitTime,
                                (LONG64)KeQueryInterruptTime());
    if (NT_SUCCESS(Status))
        (VOID)InterlockedIncrement(&Adapter->DeviceDestroySuccessCount);
    else
        (VOID)InterlockedIncrement(&Adapter->DeviceDestroyFailureCount);
    AgxwG17RenderNoteDeviceDdi(Adapter);
}

_Use_decl_annotations_
NTSTATUS AgxwCreateDevice(HANDLE hAdapter,
                          DXGKARG_CREATEDEVICE *pCreateDevice)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    PAGXW_DEVICE device;
    struct agxw_vm_description description;
    HANDLE runtime_handle;
    int32_t backend_status;
    uint32_t vm_id;
    int result;

    AgxwTraceCreateDevice(adapter, 0u, STATUS_PENDING, pCreateDevice);

    if (adapter == NULL || pCreateDevice == NULL) {
        AgxwTraceCreateDevice(adapter, 1u, STATUS_NO_MEMORY, pCreateDevice);
        return STATUS_NO_MEMORY;
    }
    if (!AgxwDeviceAdapterReady(adapter)) {
        AgxwTraceCreateDevice(adapter, 2u, STATUS_NO_MEMORY, pCreateDevice);
        return STATUS_NO_MEMORY;
    }
    /* dxgkrnl creates a dedicated GdiDevice while applying a validated
     * display topology. It is an ordinary process-owned GPU-VA device, not a
     * scheduler SystemDevice; reject only the reserved bits. The live secure
     * console SetDisplayConfig path supplies exactly Flags.Value == 2 here. */
    if ((pCreateDevice->Flags.Value & ~0x3u) != 0u) {
        AgxwTraceCreateDevice(adapter, 3u, STATUS_NO_MEMORY, pCreateDevice);
        return STATUS_NO_MEMORY;
    }
    device = (PAGXW_DEVICE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*device), AGXW_DEVICE_POOL_TAG);
    if (device == NULL) {
        AgxwTraceCreateDevice(adapter, 4u, STATUS_NO_MEMORY, pCreateDevice);
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(device, sizeof(*device));

    /* The target dxgkrnl's scheduler SystemDevice call supplies hDevice as
     * NULL even though the public header describes an in/out runtime handle.
     * The KMD never calls back through this cookie, so use the durable driver
     * object identity when the optional runtime cookie is absent. */
    runtime_handle = pCreateDevice->hDevice != NULL
                         ? pCreateDevice->hDevice
                         : (HANDLE)device;

    device->Magic = AGXW_DEVICE_MAGIC;
    device->Adapter = adapter;
    device->RuntimeHandle = runtime_handle;
    device->KmdProcess = pCreateDevice->hKmdProcess;
    device->Pasid = pCreateDevice->Pasid;
    device->CreateFlags = pCreateDevice->Flags.Value;
    device->SystemDevice = pCreateDevice->Flags.SystemDevice ? TRUE : FALSE;
    device->GdiDevice = pCreateDevice->Flags.GdiDevice ? TRUE : FALSE;
    if (!device->SystemDevice &&
        !NT_SUCCESS(AgxwInitializeUserUatDevice(device))) {
        AgxwTraceCreateDevice(adapter, 5u, STATUS_NO_MEMORY, pCreateDevice);
        ExFreePoolWithTag(device, AGXW_DEVICE_POOL_TAG);
        return STATUS_NO_MEMORY;
    }

    (void)agxw_vm_description_init_profile(&description, AgxwHardwareProfile(adapter));
    description.runtime_device_cookie = (uint64_t)(ULONG_PTR)runtime_handle;
    description.process_cookie = (uint64_t)(ULONG_PTR)pCreateDevice->hKmdProcess;
    description.pasid = pCreateDevice->Pasid;

    AgxwDeviceLock(adapter);
    /* StopDevice uses the same lock. Recheck after acquiring it so a device
     * cannot race hardware teardown after the optimistic readiness check. */
    if (!AgxwDeviceAdapterReady(adapter)) {
        (VOID)AgxwDestroyUserUatDeviceLocked(device);
        AgxwDeviceUnlock(adapter);
        ExFreePoolWithTag(device, AGXW_DEVICE_POOL_TAG);
        AgxwTraceCreateDevice(adapter, 6u, STATUS_NO_MEMORY, pCreateDevice);
        return STATUS_NO_MEMORY;
    }
    /* DestroyProcess uses this same lock. Take an explicit reference even for
     * ordinary devices; the reference is essential for a SystemDevice,
     * because it deliberately owns no user VM slot. */
    if (!AgxwProcessDeviceCompatible(
            adapter, pCreateDevice->hKmdProcess, pCreateDevice->Pasid) ||
        !AgxwProcessDeviceReferenceLocked(
            adapter, pCreateDevice->hKmdProcess, pCreateDevice->Pasid,
            &device->SystemProcessOwner)) {
        (VOID)AgxwDestroyUserUatDeviceLocked(device);
        AgxwDeviceUnlock(adapter);
        ExFreePoolWithTag(device, AGXW_DEVICE_POOL_TAG);
        AgxwTraceCreateDevice(adapter, 7u, STATUS_NO_MEMORY, pCreateDevice);
        return STATUS_NO_MEMORY;
    }
    if (device->SystemDevice) {
        /* VidMm's system paging device exists only to own its paging context.
         * Giving it a user ASID would publish a second root whose process and
         * lifetime semantics are not defined by WDDM. */
        AgxwDeviceUnlock(adapter);
        pCreateDevice->hDevice = device;
        AgxwTraceCreateDevice(adapter, 0x80000001u, STATUS_SUCCESS,
                              pCreateDevice);
        return STATUS_SUCCESS;
    }
    result = agxw_vm_create_profile(AgxwHardwareProfile(adapter), &adapter->VmTable, &adapter->VmBackend,
                            &description, &vm_id, &backend_status);
    if (result != AGXW_VM_OK) {
        if (!AgxwProcessDeviceDereferenceLocked(
                adapter, pCreateDevice->hKmdProcess)) {
            result = AGXW_VM_ERR_STATE;
        }
        (VOID)AgxwDestroyUserUatDeviceLocked(device);
    } else {
        device->VmId = vm_id;
        adapter->UserDevices[vm_id] = device;
    }
    AgxwDeviceUnlock(adapter);
    /* G17 render: the VM backend journals under DeviceLock; persist now. */
    if (AgxwUsesAgx3Backend(adapter))
        AgxwG17RenderFlushJournal(adapter);
    if (result != AGXW_VM_OK) {
        AGXW_UNUSED(backend_status);
        (VOID)InterlockedIncrement(&adapter->DeviceCreateFailures);
        (VOID)InterlockedExchange(&adapter->DeviceCreateLastFailDetail, 8);
        (VOID)InterlockedExchange(&adapter->DeviceCreateLastFailStatus,
                                  (LONG)result);
        (VOID)InterlockedExchange64(&adapter->DeviceCreateLastFailTime,
                                    (LONG64)KeQueryInterruptTime());
        AgxwG17RenderNoteDeviceDdi(adapter);
        AgxwWriteAdmissionTrace(
            adapter, AGXW_ADMISSION_CREATE_DEVICE,
            8u, STATUS_NO_MEMORY, (UINT32)result,
            (UINT32)backend_status, pCreateDevice->Flags.Value,
            AGXW_DIAG_PERSIST_FAILURE);
        ExFreePoolWithTag(device, AGXW_DEVICE_POOL_TAG);
        /* DxgkDdiCreateDevice's public contract permits only NO_MEMORY as a
         * failure. Detailed VM/backend causes remain internal invariants. */
        return STATUS_NO_MEMORY;
    }

    pCreateDevice->hDevice = device;
    (VOID)InterlockedExchange64(&adapter->DeviceCreateLastOkTime,
                                (LONG64)KeQueryInterruptTime());
    AgxwWriteAdmissionTrace(
        adapter, AGXW_ADMISSION_CREATE_DEVICE,
        0x80000000u, STATUS_SUCCESS, device->VmId,
        device->SystemProcessOwner != FALSE ? 1u : 0u,
        pCreateDevice->Flags.Value, AGXW_DIAG_PERSIST_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDestroyDevice(HANDLE hDevice)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)hDevice;
    PAGXW_ADAPTER adapter;
    struct agxw_vm_slot vm_slot;
    NTSTATUS status;
    int32_t backend_status;
    int result;

    if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
        device->Adapter == NULL ||
        (!device->SystemDevice && device->VmId == 0u)) {
        return STATUS_INVALID_HANDLE;
    }
    adapter = device->Adapter;
    (VOID)InterlockedIncrement(&adapter->DeviceDestroyEntryCount);
    (VOID)InterlockedExchange64(&adapter->DeviceDestroyLastEntryTime,
                                (LONG64)KeQueryInterruptTime());

    AgxwDeviceLock(adapter);
    /* 0.48.0.0: pre-drain any inflight or queued G17 work for this VM with
     * DeviceLock RELEASED so device teardown (e.g. closing/minimizing windows)
     * never sleeps inside DeviceLock and stalls DWM submissions/completions.
     * A departing VM's submits that never reached the firmware are cancelled
     * at once (their fences retire in ring order); only work already on the
     * firmware is drained, for up to AGXW_DESTROY_PREDRAIN_MS. */
    if (!device->SystemDevice && AgxwUsesAgx3Backend(adapter) &&
        KeGetCurrentIrql() == PASSIVE_LEVEL) {
        ULONGLONG waitStart = KeQueryInterruptTime();
        BOOLEAN busyAtEntry =
            AgxwG17RenderVmBusyLocked(adapter, device->VmId);
        BOOLEAN expired = FALSE;

        for (;;) {
            if (!AgxwG17RenderVmBusyLocked(adapter, device->VmId))
                break;
            (VOID)AgxwG17RenderCancelDepartingVmLocked(adapter,
                                                       device->VmId);
            if (!AgxwG17RenderVmBusyLocked(adapter, device->VmId))
                break;
            if (KeQueryInterruptTime() - waitStart >=
                AGXW_DESTROY_PREDRAIN_MS * 10000ULL) {
                expired = TRUE;
                break;
            }
            AgxwG17RenderPrepareIdleWaitLocked(adapter);
            AgxwDeviceUnlock(adapter);
            (VOID)AgxwCompletionWakeFromG17Irq(adapter);
            AgxwG17RenderWaitIdleEvent(adapter, -10000ll);
            AgxwDeviceLock(adapter);
        }
        if (busyAtEntry)
            AgxwG17RenderNoteDestroyPredrain(
                adapter, TRUE,
                (ULONG)((KeQueryInterruptTime() - waitStart) / 10000ULL),
                expired);
    }
    if (device->OpenAllocationCount != 0u ||
        device->SystemContextCount != 0u ||
        device->InternalContextCount != 0u) {
        AgxwDeviceUnlock(adapter);
        AgxwTraceDestroyDeviceResult(
            adapter, 1u, AGXW_VM_ERR_BUSY, STATUS_SUCCESS,
            STATUS_DEVICE_BUSY);
        return STATUS_DEVICE_BUSY;
    }
    if (!device->SystemDevice) {
        /* Preflight the portable VM before detaching this device's alias from
         * the shared process heap/mapper. agxw_vm_destroy rejects a slot with
         * live child references; discovering that only after heap detach and
         * UserUAT dereference would strand the still-live context with neither
         * mapping owner. DeviceLock keeps the snapshot stable through the
         * eventual destroy. */
        result = agxw_vm_lookup(
            &adapter->VmTable, device->VmId, &vm_slot);
        if (result != AGXW_VM_OK ||
            vm_slot.description.runtime_device_cookie !=
                (uint64_t)(ULONG_PTR)device->RuntimeHandle ||
            vm_slot.description.process_cookie !=
                (uint64_t)(ULONG_PTR)device->KmdProcess ||
            vm_slot.description.pasid != device->Pasid) {
            AgxwDeviceUnlock(adapter);
            AgxwTraceDestroyDeviceResult(
                adapter, 8u, result, STATUS_SUCCESS,
                STATUS_INVALID_DEVICE_STATE);
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (vm_slot.live_references != 0u) {
            AgxwDeviceUnlock(adapter);
            AgxwTraceDestroyDeviceResult(
                adapter, 9u, AGXW_VM_ERR_BUSY, STATUS_SUCCESS,
                STATUS_DEVICE_BUSY);
            return STATUS_DEVICE_BUSY;
        }
        /* Preflight the mapper before mutating the shared process heap.  The
         * final UAT generation may still own a transaction or require
         * recovery; discovering that after QueueVmHeapDestroy has detached
         * this alias (and possibly released its backing) would make a BUSY
         * return irreversible. */
        if (!AgxwUserUatDeviceCanDestroyLocked(device)) {
            AgxwDeviceUnlock(adapter);
            AgxwTraceDestroyDeviceResult(
                adapter, 3u, AGXW_VM_ERR_BUSY, STATUS_SUCCESS,
                STATUS_DEVICE_BUSY);
            return STATUS_DEVICE_BUSY;
        }
        /* Submission backing lives in this device's VidMm TTBR0. Tear it down
         * while the ASID/root and UserUAT mapper are still live; only then may
         * vm_destroy withdraw the root from the TTBAT. A busy heap is a real
         * device-lifetime dependency and leaves every object intact. */
        NTSTATUS queue_status = AgxwQueueVmHeapDestroyLocked(device);

        if (!NT_SUCCESS(queue_status)) {
            AgxwDeviceUnlock(adapter);
            AgxwTraceDestroyDeviceResult(
                adapter, 2u, AGXW_VM_ERR_BUSY, queue_status, queue_status);
            return queue_status;
        }
    }
    if (device->SystemDevice) {
        result = AgxwProcessDeviceDereferenceLocked(
                     adapter, device->KmdProcess)
                     ? AGXW_VM_OK
                     : AGXW_VM_ERR_STATE;
        backend_status = STATUS_SUCCESS;
    } else {
        BOOLEAN restored_system_process_owner = FALSE;

        /* The per-device mapper imports the VM's live TTBR0 root. Withdraw
         * that dependency before vm_destroy unpublishes and frees the root.
         * A failed unconfigure leaves the VM and process reference intact so
         * dxgkrnl can retry the same device teardown safely. */
        status = AgxwDestroyUserUatDeviceLocked(device);
        if (!NT_SUCCESS(status)) {
            AgxwDeviceUnlock(adapter);
            AgxwTraceDestroyDeviceResult(
                adapter, 4u, AGXW_VM_ERR_STATE, status, status);
            return status;
        }

        /* Drop the process edge while DeviceLock excludes DestroyProcess.
         * If the hardware-first VM destroy asks for a retry, restore that
         * reference before exposing the failure. This avoids the previous
         * irreversible VM-destroy -> mapper-unconfigure ordering and keeps
         * every remaining failure retryable. */
        if (!AgxwProcessDeviceDereferenceLocked(
                adapter, device->KmdProcess)) {
            AgxwDeviceUnlock(adapter);
            AgxwTraceDestroyDeviceResult(
                adapter, 5u, AGXW_VM_ERR_STATE, STATUS_SUCCESS,
                STATUS_INVALID_DEVICE_STATE);
            return STATUS_INVALID_DEVICE_STATE;
        }
        result = agxw_vm_destroy(&adapter->VmTable, &adapter->VmBackend,
                                 device->VmId, &backend_status);
        if (result != AGXW_VM_OK) {
            if (!AgxwProcessDeviceReferenceLocked(
                    adapter, device->KmdProcess, device->Pasid,
                    &restored_system_process_owner) ||
                restored_system_process_owner !=
                    device->SystemProcessOwner) {
                (VOID)InterlockedExchange(&adapter->PagingPoisoned, 1);
                result = AGXW_VM_ERR_STATE;
                backend_status = STATUS_INVALID_DEVICE_STATE;
                AgxwDeviceUnlock(adapter);
                AgxwTraceDestroyDeviceResult(
                    adapter, 7u, result, backend_status,
                    STATUS_INVALID_DEVICE_STATE);
                return STATUS_INVALID_DEVICE_STATE;
            }
        } else {
            adapter->UserDevices[device->VmId] = NULL;
            AgxwSubmitResolutionInvalidateLocked(adapter);
            AgxwDetachSourceAliasesOnResetLocked(adapter, FALSE, device->VmId);
        }
    }
    AgxwDeviceUnlock(adapter);
    if (result != AGXW_VM_OK) {
        NTSTATUS status = AgxwVmStatusToNtStatus(result, backend_status);

        AgxwTraceDestroyDeviceResult(
            adapter, 6u, result, backend_status, status);
        return status;
    }

    device->Magic = 0;
    ExFreePoolWithTag(device, AGXW_DEVICE_POOL_TAG);
    AgxwTraceDestroyDeviceResult(
        adapter, 0u, result, backend_status, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}
