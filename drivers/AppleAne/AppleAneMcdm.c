/* SPDX-License-Identifier: MIT */
/*
 * AppleAneMcdm.c - Windows 11 MCDM (WDDM 2.6 ComputeOnly) NPU Miniport for
 * Apple M5 (T8142 / J813) H17 Neural Engine.
 *
 * Registers with Dxgkrnl under Class=ComputeAccelerator with
 * DXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU so Windows 11 DXCore and Task Manager
 * expose the Apple Neural Engine natively as an NPU (NPU 0), while driving
 * real H17 ANE silicon through AppleAne.c (AppleAneHw.h) and tracking genuine
 * hardware inference time via WDDM Node 0 DMA fence completion.
 */

#define DXGKDDI_INTERFACE_VERSION DXGKDDI_INTERFACE_VERSION_WDDM2_6

#include <ntddk.h>
#include <dispmprt.h>
#include <intrin.h>

#include "AppleAneIoctl.h"
#include "AppleAneHw.h"

#define ANE_MCDM_POOL_TAG          'MNAE'
#define ANE_MCDM_NODE_COUNT        1u
#define ANE_MCDM_NODE_NEURAL       0u
#define ANE_MCDM_SEGMENT_APERTURE  1u
#define ANE_MCDM_SEGMENT_SET       1u
#define ANE_MCDM_SEGMENT_SIZE      (1024ULL * 1024ULL * 1024ULL) /* 1 GiB shared UMA aperture */
#define ANE_MCDM_DMA_BUF_SIZE      (64u * 1024u)
#define ANE_MCDM_PAGE_SIZE_16K     (16u * 1024u)
#define ANE_MCDM_VA_BITS           39u
#define ANE_MCDM_PT_LEVELS         3u
#define ANE_MCDM_WORK_RING_SIZE    64u

#define ANE_PHYSICAL_ADAPTER_CAPS_MIN_BYTES \
    ((ULONG)(FIELD_OFFSET(DXGK_PHYSICALADAPTERCAPS, Flags) + sizeof(DXGK_PHYSICALADAPTERFLAGS)))

typedef struct _ANE_MCDM_WORK_ITEM {
    UINT NodeOrdinal;
    UINT FenceId;
    BOOLEAN HasExecReq;
    ANE_SUBMIT_EXEC_REQ ExecReq;
} ANE_MCDM_WORK_ITEM;

typedef struct _ANE_MCDM_ADAPTER {
    PDEVICE_OBJECT PhysicalDeviceObject;
    DXGKRNL_INTERFACE DxgkInterface;
    DXGK_DEVICE_INFO DeviceInfo;
    BOOLEAN Started;
    BOOLEAN Stopping;
    BOOLEAN HasInterrupt;

    ANE_HW_HANDLE Hw;
    NTSTATUS StartHwStatus;

    /* Diagnostics */
    UNICODE_STRING ServiceRegPath;
    WCHAR ServiceRegBuf[256];
    volatile LONG LastStep;
    volatile LONG LastStatus;
    volatile LONG LastQaiType;
    volatile LONG LastQaiStatus;
    volatile LONG64 QaiMask;
    volatile LONG FencesSubmitted;
    volatile LONG FencesCompleted;
    volatile LONG LastSubmittedFence;
    volatile LONG LastCompletedFence;
    volatile LONG EscapeCount;

    /* Async Node 0 completion worker */
    KSPIN_LOCK WorkLock;
    KSPIN_LOCK NotifyLock;
    KEVENT WorkEvent;
    KEVENT StopEvent;
    PKTHREAD WorkerThread;
    ANE_MCDM_WORK_ITEM WorkRing[ANE_MCDM_WORK_RING_SIZE];
    ULONG WorkHead;
    ULONG WorkTail;
} ANE_MCDM_ADAPTER;

typedef struct _ANE_MCDM_PROCESS {
    ANE_MCDM_ADAPTER *Adapter;
    HANDLE DxgkProcess;
    ULONGLONG RootPageTableOffset;
} ANE_MCDM_PROCESS;

typedef struct _ANE_MCDM_DEVICE {
    ANE_MCDM_ADAPTER *Adapter;
    HANDLE DxgkDevice;
    ANE_MCDM_PROCESS *Process;
    BOOLEAN SystemDevice;
} ANE_MCDM_DEVICE;

typedef struct _ANE_MCDM_CONTEXT {
    ANE_MCDM_DEVICE *Device;
    UINT NodeOrdinal;
    BOOLEAN SystemContext;
} ANE_MCDM_CONTEXT;

typedef struct _ANE_MCDM_ALLOCATION {
    ANE_MCDM_ADAPTER *Adapter;
    SIZE_T Size;
} ANE_MCDM_ALLOCATION;

typedef struct _ANE_SYNC_NOTIFY_CTX {
    ANE_MCDM_ADAPTER *Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
} ANE_SYNC_NOTIFY_CTX;

static UNICODE_STRING g_ServiceRegPath = { 0 };
static WCHAR g_ServiceRegBuf[256];

/* --------------------------------------------------------- Diagnostics */

static VOID
AneDiagWriteDword(_In_opt_ const UNICODE_STRING *ServicePath, _In_ PCWSTR Name, _In_ ULONG Val)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !ServicePath || ServicePath->Length == 0)
        return;

    OBJECT_ATTRIBUTES oa;
    HANDLE svcKey = NULL;
    HANDLE diagKey = NULL;
    UNICODE_STRING subName, valName;

    InitializeObjectAttributes(&oa, (PUNICODE_STRING)ServicePath,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&svcKey, KEY_CREATE_SUB_KEY, &oa)))
        return;

    RtlInitUnicodeString(&subName, L"Diagnostics");
    InitializeObjectAttributes(&oa, &subName, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, svcKey, NULL);
    if (NT_SUCCESS(ZwCreateKey(&diagKey, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL))) {
        RtlInitUnicodeString(&valName, Name);
        (VOID)ZwSetValueKey(diagKey, &valName, 0, REG_DWORD, &Val, sizeof(Val));
        ZwClose(diagKey);
    }
    ZwClose(svcKey);
}

static VOID
AneDiagNote(_In_opt_ ANE_MCDM_ADAPTER *Adapter, _In_ ULONG Step, _In_ NTSTATUS Status)
{
    const UNICODE_STRING *path = (Adapter && Adapter->ServiceRegPath.Length)
                                     ? &Adapter->ServiceRegPath
                                     : &g_ServiceRegPath;
    if (Adapter) {
        InterlockedExchange(&Adapter->LastStep, (LONG)Step);
        InterlockedExchange(&Adapter->LastStatus, (LONG)Status);
    }
    AneDiagWriteDword(path, L"LastStep", Step);
    AneDiagWriteDword(path, L"LastStatus", (ULONG)Status);
}

/* --------------------------------------------------------- Fence Completion */

static BOOLEAN
AneSyncNotifyCallback(_In_ PVOID Context)
{
    ANE_SYNC_NOTIFY_CTX *ctx = (ANE_SYNC_NOTIFY_CTX *)Context;
    ANE_MCDM_ADAPTER *a = ctx->Adapter;

    if (!a || !a->DxgkInterface.DxgkCbNotifyInterrupt || !a->DxgkInterface.DeviceHandle)
        return FALSE;

    a->DxgkInterface.DxgkCbNotifyInterrupt(a->DxgkInterface.DeviceHandle, &ctx->Data);
    if (a->DxgkInterface.DxgkCbQueueDpc)
        (VOID)a->DxgkInterface.DxgkCbQueueDpc(a->DxgkInterface.DeviceHandle);
    return TRUE;
}

static VOID
AneMcdmCompleteFence(_In_ ANE_MCDM_ADAPTER *Adapter, _In_ UINT NodeOrdinal, _In_ UINT FenceId)
{
    if (!Adapter || !Adapter->Started || Adapter->Stopping)
        return;

    ANE_SYNC_NOTIFY_CTX ctx;
    RtlZeroMemory(&ctx, sizeof(ctx));
    ctx.Adapter = Adapter;
    ctx.Data.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    ctx.Data.DmaCompleted.SubmissionFenceId = FenceId;
    ctx.Data.DmaCompleted.NodeOrdinal = NodeOrdinal;
    ctx.Data.DmaCompleted.EngineOrdinal = 0u;

    BOOLEAN cbRet = FALSE;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    if (Adapter->HasInterrupt && Adapter->DxgkInterface.DxgkCbSynchronizeExecution) {
        st = Adapter->DxgkInterface.DxgkCbSynchronizeExecution(
            Adapter->DxgkInterface.DeviceHandle,
            AneSyncNotifyCallback,
            &ctx,
            0u,
            &cbRet);
    }

    if (!NT_SUCCESS(st) || !cbRet) {
        /* Root-enumerated (no hardware IRQ resource) or non-interrupt path:
         * notify at DISPATCH_LEVEL under NotifyLock. */
        KIRQL oldIrql;
        KeAcquireSpinLock(&Adapter->NotifyLock, &oldIrql);
        (VOID)AneSyncNotifyCallback(&ctx);
        KeReleaseSpinLock(&Adapter->NotifyLock, oldIrql);
    }

    InterlockedExchange(&Adapter->LastCompletedFence, (LONG)FenceId);
    InterlockedIncrement(&Adapter->FencesCompleted);
}

static VOID
AneMcdmQueueWork(
    _In_ ANE_MCDM_ADAPTER *Adapter,
    _In_ UINT NodeOrdinal,
    _In_ UINT FenceId,
    _In_opt_ const ANE_SUBMIT_EXEC_REQ *ExecReq)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&Adapter->WorkLock, &oldIrql);
    ULONG nextHead = (Adapter->WorkHead + 1u) % ANE_MCDM_WORK_RING_SIZE;
    if (nextHead != Adapter->WorkTail) {
        ANE_MCDM_WORK_ITEM *item = &Adapter->WorkRing[Adapter->WorkHead];
        item->NodeOrdinal = NodeOrdinal;
        item->FenceId = FenceId;
        if (ExecReq && ExecReq->Magic == ANE_SUBMIT_MAGIC) {
            item->HasExecReq = TRUE;
            item->ExecReq = *ExecReq;
        } else {
            item->HasExecReq = FALSE;
            RtlZeroMemory(&item->ExecReq, sizeof(item->ExecReq));
        }
        Adapter->WorkHead = nextHead;
        InterlockedExchange(&Adapter->LastSubmittedFence, (LONG)FenceId);
        InterlockedIncrement(&Adapter->FencesSubmitted);
    }
    KeReleaseSpinLock(&Adapter->WorkLock, oldIrql);
    KeSetEvent(&Adapter->WorkEvent, IO_NO_INCREMENT, FALSE);
}

static VOID
AneMcdmWorkerThread(_In_ PVOID StartContext)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)StartContext;
    PVOID waitObjs[2] = { &a->WorkEvent, &a->StopEvent };

    for (;;) {
        NTSTATUS wt = KeWaitForMultipleObjects(2u, waitObjs, WaitAny, Executive,
                                               KernelMode, FALSE, NULL, NULL);
        if (wt == STATUS_WAIT_1)
            break;

        for (;;) {
            ANE_MCDM_WORK_ITEM item;
            BOOLEAN haveItem = FALSE;
            KIRQL oldIrql;

            KeAcquireSpinLock(&a->WorkLock, &oldIrql);
            if (a->WorkTail != a->WorkHead) {
                item = a->WorkRing[a->WorkTail];
                a->WorkTail = (a->WorkTail + 1u) % ANE_MCDM_WORK_RING_SIZE;
                haveItem = TRUE;
            }
            KeReleaseSpinLock(&a->WorkLock, oldIrql);

            if (!haveItem)
                break;

            if (item.HasExecReq && a->Hw && !a->Stopping) {
                /* Run genuine Apple H17 ANE hardware inference while WDDM Node 0 fence is in flight. */
                (VOID)AneHwExecuteExisting(
                    a->Hw,
                    item.ExecReq.ProgramHandle,
                    item.ExecReq.ProcedureId,
                    item.ExecReq.RepeatCount);
            }

            AneMcdmCompleteFence(a, item.NodeOrdinal, item.FenceId);
        }

        if (a->Stopping)
            break;
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* --------------------------------------------------------- Lifecycle DDIs */

static VOID
AneDdiUnload(VOID)
{
    AneDiagNote(NULL, 99u, STATUS_SUCCESS);
}

static NTSTATUS
AneDdiAddDevice(_In_ PDEVICE_OBJECT PhysicalDeviceObject, _Out_ PVOID *MiniportDeviceContext)
{
    if (!PhysicalDeviceObject || !MiniportDeviceContext)
        return STATUS_INVALID_PARAMETER;
    *MiniportDeviceContext = NULL;

    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(ANE_MCDM_ADAPTER), ANE_MCDM_POOL_TAG);
    if (!a)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(a, sizeof(*a));

    a->PhysicalDeviceObject = PhysicalDeviceObject;
    KeInitializeSpinLock(&a->WorkLock);
    KeInitializeSpinLock(&a->NotifyLock);
    KeInitializeEvent(&a->WorkEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&a->StopEvent, NotificationEvent, FALSE);

    if (g_ServiceRegPath.Length > 0 && g_ServiceRegPath.Length < sizeof(a->ServiceRegBuf)) {
        RtlCopyMemory(a->ServiceRegBuf, g_ServiceRegPath.Buffer, g_ServiceRegPath.Length);
        a->ServiceRegPath.Buffer = a->ServiceRegBuf;
        a->ServiceRegPath.Length = g_ServiceRegPath.Length;
        a->ServiceRegPath.MaximumLength = sizeof(a->ServiceRegBuf);
    }

    NTSTATUS st = AneHwCreate(&a->Hw);
    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(a, ANE_MCDM_POOL_TAG);
        return st;
    }

    *MiniportDeviceContext = a;
    AneDiagNote(a, 10u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiRemoveDevice(_In_ PVOID MiniportDeviceContext)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)MiniportDeviceContext;
    if (!a)
        return STATUS_SUCCESS;

    AneDiagNote(a, 90u, STATUS_SUCCESS);
    if (a->Hw) {
        AneHwDestroy(a->Hw);
        a->Hw = NULL;
    }
    ExFreePoolWithTag(a, ANE_MCDM_POOL_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiStartDevice(
    _In_ PVOID MiniportDeviceContext,
    _In_ PDXGK_START_INFO DxgkStartInfo,
    _In_ PDXGKRNL_INTERFACE DxgkInterface,
    _Out_ PULONG NumberOfVideoPresentSources,
    _Out_ PULONG NumberOfChildren)
{
    UNREFERENCED_PARAMETER(DxgkStartInfo);
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)MiniportDeviceContext;
    if (!a || !DxgkInterface || !NumberOfVideoPresentSources || !NumberOfChildren)
        return STATUS_INVALID_PARAMETER;

    AneDiagNote(a, 20u, STATUS_PENDING);

    SIZE_T copySz = DxgkInterface->Size;
    if (copySz > sizeof(a->DxgkInterface))
        copySz = sizeof(a->DxgkInterface);
    RtlZeroMemory(&a->DxgkInterface, sizeof(a->DxgkInterface));
    RtlCopyMemory(&a->DxgkInterface, DxgkInterface, copySz);

    /* Query device info to check if ACPI/PnP provided a hardware interrupt resource
     * and capture the primary ANE engine MMIO base for SoC profile selection. */
    a->HasInterrupt = FALSE;
    uint64_t enginePhys = 0ULL;
    if (a->DxgkInterface.DxgkCbGetDeviceInformation) {
        RtlZeroMemory(&a->DeviceInfo, sizeof(a->DeviceInfo));
        if (NT_SUCCESS(a->DxgkInterface.DxgkCbGetDeviceInformation(
                a->DxgkInterface.DeviceHandle, &a->DeviceInfo)) &&
            a->DeviceInfo.TranslatedResourceList != NULL) {
            PCM_RESOURCE_LIST rl = a->DeviceInfo.TranslatedResourceList;
            for (ULONG i = 0; i < rl->Count; ++i) {
                PCM_PARTIAL_RESOURCE_LIST prl = &rl->List[i].PartialResourceList;
                for (ULONG j = 0; j < prl->Count; ++j) {
                    PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = &prl->PartialDescriptors[j];
                    if (desc->Type == CmResourceTypeInterrupt) {
                        a->HasInterrupt = TRUE;
                    } else if (desc->Type == CmResourceTypeMemory &&
                               enginePhys == 0ULL &&
                               desc->u.Memory.Length >= 0x1000000u) {
                        enginePhys = (uint64_t)desc->u.Memory.Start.QuadPart;
                    }
                }
            }
        }
    }
    if (enginePhys != 0ULL && a->Hw) {
        AneHwConfigureFromResources(a->Hw, enginePhys);
    }

    /* MCDM ComputeOnly adapter: 0 video sources, 0 display children */
    *NumberOfVideoPresentSources = 0u;
    *NumberOfChildren = 0u;

    /* Start completion worker thread before VidMm/VidSch begins submitting paging fences */
    a->Stopping = FALSE;
    KeClearEvent(&a->StopEvent);
    KeClearEvent(&a->WorkEvent);
    a->WorkHead = 0u;
    a->WorkTail = 0u;

    HANDLE threadHandle = NULL;
    NTSTATUS st = PsCreateSystemThread(&threadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                       AneMcdmWorkerThread, a);
    if (!NT_SUCCESS(st)) {
        AneDiagNote(a, 21u, st);
        return st;
    }
    st = ObReferenceObjectByHandle(threadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                   (PVOID *)&a->WorkerThread, NULL);
    ZwClose(threadHandle);
    if (!NT_SUCCESS(st)) {
        KeSetEvent(&a->StopEvent, IO_NO_INCREMENT, FALSE);
        AneDiagNote(a, 22u, st);
        return st;
    }

    /* Bring up real Apple ANE silicon (ADT/handoff -> PMGR -> DART -> RTKit) */
    a->StartHwStatus = AneHwInit(a->Hw, ANE_STAGE_READY);
    AneDiagWriteDword(&a->ServiceRegPath, L"StartHwStatus", (ULONG)a->StartHwStatus);
    AneDiagWriteDword(&a->ServiceRegPath, L"HasInterrupt", a->HasInterrupt ? 1u : 0u);
    {
        ANE_CAPS_OUT caps;
        uint32_t written = 0u;
        RtlZeroMemory(&caps, sizeof(caps));
        if (NT_SUCCESS(AneHwDispatch(a->Hw, IOCTL_ANE_GET_CAPS, NULL, 0u,
                                     &caps, sizeof(caps), &written))) {
            AneDiagWriteDword(&a->ServiceRegPath, L"HwSocId", caps.SocId);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwStage", caps.Stage);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwFailStep", caps.FailStep);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwLastError", caps.LastError);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwPmgrSys", caps.PmgrSys);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwPmgrCpu", caps.PmgrCpu);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwPmgrSub", caps.PmgrSub);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwWrapperStatus", caps.WrapperStatus);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwCeStateLo", (ULONG)(caps.CeState & 0xffffffffULL));
            AneDiagWriteDword(&a->ServiceRegPath, L"HwScratch0", caps.Scratch[0]);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwScratch7", caps.Scratch[7]);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwDartVer0", caps.DartVer[0]);
            AneDiagWriteDword(&a->ServiceRegPath, L"HwDartErr0", caps.DartErr[0]);
        }
    }

    /* Offer the ISP its peer endpoint (MLVNR) once the firmware serves requests. */
    if (NT_SUCCESS(a->StartHwStatus)) {
        NTSTATUS pst = AneHwPeerStart(a->Hw);
        AneDiagWriteDword(&a->ServiceRegPath, L"PeerStartStatus", (ULONG)pst);
    }

    a->Started = TRUE;
    AneDiagNote(a, 29u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiStopDevice(_In_ PVOID MiniportDeviceContext)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)MiniportDeviceContext;
    if (!a)
        return STATUS_SUCCESS;

    /* The ISP lets go of its endpoint while this engine is still up. */
    if (a->Hw) {
        ANE_HW_PEER_STATS ps;
        AneHwPeerStats(a->Hw, &ps);
        AneDiagWriteDword(&a->ServiceRegPath, L"PeerMapped", ps.Mapped);
        AneDiagWriteDword(&a->ServiceRegPath, L"PeerReports", ps.Reports);
        AneDiagWriteDword(&a->ServiceRegPath, L"PeerErrors", ps.Errors);
        AneDiagWriteDword(&a->ServiceRegPath, L"PeerLastError", ps.LastError);
        AneHwPeerStop(a->Hw);
    }

    a->Stopping = TRUE;
    a->Started = FALSE;
    KeSetEvent(&a->StopEvent, IO_NO_INCREMENT, FALSE);
    if (a->WorkerThread) {
        KeWaitForSingleObject(a->WorkerThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(a->WorkerThread);
        a->WorkerThread = NULL;
    }
    AneDiagNote(a, 80u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiDispatchIoRequest(_In_ PVOID MiniportDeviceContext, _In_ ULONG VidPnSourceId,
                        _In_ PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(VidPnSourceId);
    if (VideoRequestPacket && VideoRequestPacket->StatusBlock)
        VideoRequestPacket->StatusBlock->Status = STATUS_NOT_SUPPORTED;
    return STATUS_NOT_SUPPORTED;
}

static BOOLEAN
AneDdiInterruptRoutine(_In_ PVOID MiniportDeviceContext, _In_ ULONG MessageNumber)
{
    UNREFERENCED_PARAMETER(MessageNumber);
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)MiniportDeviceContext;
    if (!a || !a->Hw)
        return FALSE;
    BOOLEAN mine = AneHwIsrAck(a->Hw);
    /* The ISP peer's work arrives while nothing waits: let the DPC wake its service. */
    if (mine && AneHwPeerActive(a->Hw) && a->DxgkInterface.DxgkCbQueueDpc)
        (VOID)a->DxgkInterface.DxgkCbQueueDpc(a->DxgkInterface.DeviceHandle);
    return mine;
}

static VOID
AneDdiDpcRoutine(_In_ PVOID MiniportDeviceContext)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)MiniportDeviceContext;
    if (a && a->Hw)
        AneHwPeerKick(a->Hw);
    if (a && a->DxgkInterface.DxgkCbNotifyDpc && a->DxgkInterface.DeviceHandle) {
        a->DxgkInterface.DxgkCbNotifyDpc(a->DxgkInterface.DeviceHandle);
    }
}

static NTSTATUS
AneDdiQueryChildRelations(_In_ PVOID MiniportDeviceContext,
                          _Inout_updates_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
                          _In_ ULONG ChildRelationsSize)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    if (ChildRelations && ChildRelationsSize >= sizeof(DXGK_CHILD_DESCRIPTOR))
        RtlZeroMemory(ChildRelations, ChildRelationsSize);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiQueryChildStatus(_In_ PVOID MiniportDeviceContext, _Inout_ PDXGK_CHILD_STATUS ChildStatus,
                       _In_ BOOLEAN NonDestructiveOnly)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(ChildStatus);
    UNREFERENCED_PARAMETER(NonDestructiveOnly);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS
AneDdiQueryDeviceDescriptor(_In_ PVOID MiniportDeviceContext, _In_ ULONG ChildUid,
                            _Inout_ PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(ChildUid);
    UNREFERENCED_PARAMETER(DeviceDescriptor);
    return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
}

static NTSTATUS
AneDdiSetPowerState(_In_ PVOID MiniportDeviceContext, _In_ ULONG DeviceUid,
                    _In_ DEVICE_POWER_STATE DevicePowerState, _In_ POWER_ACTION ActionType)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)MiniportDeviceContext;

    UNREFERENCED_PARAMETER(DeviceUid);
    UNREFERENCED_PARAMETER(ActionType);

    if (!a || !a->Hw)
        return STATUS_SUCCESS;

    /*
     * The engine is stopped on the way down, so D0 can always boot it from the
     * powered-off state: after a short D3, an aborted sleep and hibernation alike.
     */
    if (DevicePowerState != PowerDeviceD0)
        AneHwSuspend(a->Hw);
    else
        a->StartHwStatus = AneHwResume(a->Hw);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiNotifyAcpiEvent(_In_ PVOID MiniportDeviceContext, _In_ DXGK_EVENT_TYPE EventType,
                      _In_ ULONG Event, _In_ PVOID Argument, _Out_ PULONG AcpiFlags)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(EventType);
    UNREFERENCED_PARAMETER(Event);
    UNREFERENCED_PARAMETER(Argument);
    if (AcpiFlags)
        *AcpiFlags = 0u;
    return STATUS_SUCCESS;
}

static VOID
AneDdiResetDevice(_In_ PVOID MiniportDeviceContext)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
}

static NTSTATUS
AneDdiCollectDbgInfo(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_COLLECTDBGINFO *pCollectDbgInfo)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pCollectDbgInfo);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiControlInterrupt(_In_ CONST HANDLE hAdapter, _In_ CONST DXGK_INTERRUPT_TYPE InterruptType,
                       _In_ BOOLEAN EnableInterrupt)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(InterruptType);
    UNREFERENCED_PARAMETER(EnableInterrupt);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiControlInterrupt2(_In_ CONST HANDLE hAdapter,
                        _In_ CONST DXGKARG_CONTROLINTERRUPT2 InterruptControl)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(InterruptControl);
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- QueryAdapterInfo */


/* ---- SoC die temperature for Task Manager's NPU page ---------------------
 * The ANE has no sensor of its own that we know of; report the SoC die
 * hotspot (SMC TVD0, else the hottest Tf*6 key) as AppleAgxWddm does when
 * its GPU keys are unpowered. Read through AppleSmcGpio's diagnostic IOCTL,
 * at most once a second, PASSIVE_LEVEL only; any failure reports 0 (N/A). */
static const GUID kAneSmcGuid = {
    0x7f3ea6f2u, 0x96a4u, 0x4c0fu,
    { 0xb6u, 0xa8u, 0x2au, 0x8au, 0x55u, 0xe0u, 0xbeu, 0x26u }
};
typedef struct { ULONG Version, Function; UCHAR Key[4]; ULONG Size, FanIndex, TargetRpmBits; } ANE_SMC_IN;
typedef struct { ULONG SessionUp, Crashed; ULONGLONG ShmemAddress; ULONG NotificationCount, LastResultCode;
                 ULONGLONG ConnectedMask; ULONG Size; UCHAR Data[32]; ULONG KeySize; UCHAR KeyTypeCode[4];
                 ULONG KeyFlags; } ANE_SMC_OUT;
static volatile LONG gAneTempBusy;
static volatile LONG gAneTempDeciC;
static volatile LONG64 gAneTempStamp;

static BOOLEAN AneFloatToDeciC(ULONG Bits, LONG *Out)
{
    LONG e = (LONG)((Bits >> 23) & 0xFFu) - 127;
    ULONGLONG sig, deci;
    if ((Bits >> 31) || e < 2 || e > 8)
        return FALSE;
    sig = (1ULL << 23) | (Bits & 0x7FFFFFu);
    deci = (((sig * 10ULL) << (ULONG)e) + (1ULL << 22)) >> 23;
    if (deci < 50ULL || deci > 1350ULL)
        return FALSE;
    *Out = (LONG)deci;
    return TRUE;
}

static BOOLEAN AneSmcReadTemp(PDEVICE_OBJECT Dev, PFILE_OBJECT File, const char *Key, LONG *Out)
{
    ANE_SMC_IN in; ANE_SMC_OUT out; IO_STATUS_BLOCK iosb; KEVENT evt; PIRP irp; NTSTATUS st;
    LARGE_INTEGER timeout;
    RtlZeroMemory(&in, sizeof in); RtlZeroMemory(&out, sizeof out);
    in.Version = 3u; in.Function = 2u; in.Size = 4u;
    RtlCopyMemory(in.Key, Key, 4);
    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(0x480008u, Dev, &in, sizeof in, &out, sizeof out, FALSE, &evt, &iosb);
    if (irp == NULL)
        return FALSE;
    IoGetNextIrpStackLocation(irp)->FileObject = File;
    st = IoCallDriver(Dev, irp);
    if (st == STATUS_PENDING) {
        timeout.QuadPart = -10LL * 1000 * 500; /* 500 ms; the IRP is ours, so wait it out after */
        if (KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, &timeout) == STATUS_TIMEOUT) {
            IoCancelIrp(irp);
            (VOID)KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        }
        st = iosb.Status;
    }
    if (!NT_SUCCESS(st) || out.Size < 4u)
        return FALSE;
    return AneFloatToDeciC((ULONG)out.Data[0] | ((ULONG)out.Data[1] << 8) |
                           ((ULONG)out.Data[2] << 16) | ((ULONG)out.Data[3] << 24), Out);
}

static ULONG AneDieTempDeciC(void)
{
    /* Live die/fabric SMC keys (avoid boot-latched peak-hold Tf*6 keys). */
    static const char *const keys[] = {
        "TVD0", "Tp0b", "Tp2A", "Tf04", "Tf14", "Tf24", "Tf34", "Tf44"
    };
    LONG64 now = (LONG64)KeQueryInterruptTime();
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        now - InterlockedCompareExchange64(&gAneTempStamp, 0, 0) < 10000000LL ||
        InterlockedCompareExchange(&gAneTempBusy, 1, 0) != 0)
        return (ULONG)InterlockedCompareExchange(&gAneTempDeciC, 0, 0);
    {
        PZZWSTR links = NULL; LONG best = 0; ULONG i;
        if (NT_SUCCESS(IoGetDeviceInterfaces(&kAneSmcGuid, NULL, 0u, &links)) && links && links[0]) {
            UNICODE_STRING path; PFILE_OBJECT file = NULL; PDEVICE_OBJECT dev = NULL;
            RtlInitUnicodeString(&path, links);
            if (NT_SUCCESS(IoGetDeviceObjectPointer(&path, FILE_READ_DATA, &file, &dev))) {
                for (i = 0; i < RTL_NUMBER_OF(keys); i++) {
                    LONG dc = 0;
                    if (AneSmcReadTemp(dev, file, keys[i], &dc) && dc > best)
                        best = dc;
                    if (i == 0 && best > 0)
                        break;
                }
                ObDereferenceObject(file);
            }
        }
        if (links)
            ExFreePool(links);
        InterlockedExchange(&gAneTempDeciC, best);
        InterlockedExchange64(&gAneTempStamp, now);
        InterlockedExchange(&gAneTempBusy, 0);
        return (ULONG)best;
    }
}

static NTSTATUS
AneDdiQueryAdapterInfo(_In_ CONST HANDLE hAdapter,
                       _In_ CONST DXGKARG_QUERYADAPTERINFO *pQueryAdapterInfo)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)hAdapter;
    NTSTATUS status = STATUS_NOT_SUPPORTED;

    if (!a || !pQueryAdapterInfo || !pQueryAdapterInfo->pOutputData)
        return STATUS_INVALID_PARAMETER;

    ULONG qtype = (ULONG)pQueryAdapterInfo->Type;
    if (qtype < 64u) {
        LONG64 bit = (LONG64)(1ULL << qtype);
        InterlockedOr64(&a->QaiMask, bit);
    }

    switch (pQueryAdapterInfo->Type) {
    case DXGKQAITYPE_UMDRIVERPRIVATE:
        RtlZeroMemory(pQueryAdapterInfo->pOutputData, pQueryAdapterInfo->OutputDataSize);
        status = STATUS_SUCCESS;
        break;

    case DXGKQAITYPE_WDDMDEVICECAPS: {
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_WDDMDEVICECAPS)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DXGK_WDDMDEVICECAPS *dc = (DXGK_WDDMDEVICECAPS *)pQueryAdapterInfo->pOutputData;
        RtlZeroMemory(dc, pQueryAdapterInfo->OutputDataSize);
        dc->WDDMVersion = DXGKDDI_WDDMv2_6;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_DRIVERCAPS: {
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DXGK_DRIVERCAPS *caps = (DXGK_DRIVERCAPS *)pQueryAdapterInfo->pOutputData;
        RtlZeroMemory(caps, pQueryAdapterInfo->OutputDataSize);

        caps->HighestAcceptableAddress.QuadPart = -1;
        caps->MaxAllocationListSlotId = 64u;
        caps->ApertureSegmentCommitLimit = ANE_MCDM_SEGMENT_SIZE;

        /* Mandatory MCDM ComputeOnly caps (WDDM 2.6) */
        caps->WDDMVersion = DXGKDDI_WDDMv2_6;
        caps->MiscCaps.ComputeOnly = 1u;
        caps->SupportNonVGA = FALSE; /* Must be FALSE for ComputeOnly MCDM */

        caps->SchedulingCaps.MultiEngineAware = 1u;
        caps->MemoryManagementCaps.VirtualAddressingSupported = 1u;
        caps->MemoryManagementCaps.GpuMmuSupported = 1u;
        caps->MemoryManagementCaps.IoMmuSupported = 0u;
        caps->MemoryManagementCaps.PagingNode = ANE_MCDM_NODE_NEURAL;

        caps->GpuEngineTopology.NbAsymetricProcessingNodes = ANE_MCDM_NODE_COUNT;

        caps->PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_NONE;
        caps->PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
        caps->SupportPerEngineTDR = TRUE;
        caps->SupportSurpriseRemoval = TRUE;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_QUERYSEGMENT4: {
        if (!pQueryAdapterInfo->pInputData ||
            pQueryAdapterInfo->InputDataSize < sizeof(DXGK_QUERYSEGMENTIN4)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_QUERYSEGMENTOUT4)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        const DXGK_QUERYSEGMENTIN4 *in = (const DXGK_QUERYSEGMENTIN4 *)pQueryAdapterInfo->pInputData;
        if (in->PhysicalAdapterIndex != 0u) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        DXGK_QUERYSEGMENTOUT4 *out = (DXGK_QUERYSEGMENTOUT4 *)pQueryAdapterInfo->pOutputData;
        if (out->NbSegment == 0u) {
            out->NbSegment = 1u;
            status = STATUS_SUCCESS;
            break;
        }
        if (out->NbSegment < 1u || !out->pSegmentDescriptor ||
            out->SegmentDescriptorStride < sizeof(DXGK_SEGMENTDESCRIPTOR4)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        out->NbSegment = 1u;
        out->PagingBufferSegmentId = ANE_MCDM_SEGMENT_APERTURE;
        out->PagingBufferSize = ANE_MCDM_DMA_BUF_SIZE;
        out->PagingBufferPrivateDataSize = 0u;

        DXGK_SEGMENTDESCRIPTOR4 *seg = (DXGK_SEGMENTDESCRIPTOR4 *)out->pSegmentDescriptor;
        RtlZeroMemory(seg, sizeof(*seg));
        seg->Flags.Aperture = 1u;
        seg->Flags.CacheCoherent = 0u;
        seg->Flags.Use64KBPages = 1u;
        seg->Flags.LocalBudgetGroup = 1u;
        seg->Flags.NonLocalBudgetGroup = 0u;
        seg->Size = ANE_MCDM_SEGMENT_SIZE;
        seg->CommitLimit = ANE_MCDM_SEGMENT_SIZE;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_GPUMMUCAPS: {
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_GPUMMUCAPS)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DXGK_GPUMMUCAPS *mmu = (DXGK_GPUMMUCAPS *)pQueryAdapterInfo->pOutputData;
        RtlZeroMemory(mmu, pQueryAdapterInfo->OutputDataSize);
        mmu->VirtualAddressBitCount = ANE_MCDM_VA_BITS;
        mmu->PageTableLevelCount = ANE_MCDM_PT_LEVELS;
        mmu->LeafPageTableSizeFor64KPagesInBytes = ANE_MCDM_PAGE_SIZE_16K;
        mmu->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
        mmu->ReadOnlyMemorySupported = 1u;
        mmu->NoExecuteMemorySupported = 0u;
        mmu->CacheCoherentMemorySupported = 0u;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_PAGETABLELEVELDESC: {
        if (!pQueryAdapterInfo->pInputData ||
            pQueryAdapterInfo->InputDataSize < sizeof(DXGK_QUERYPAGETABLELEVELDESCIN) ||
            pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_PAGE_TABLE_LEVEL_DESC)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        const DXGK_QUERYPAGETABLELEVELDESCIN *in =
            (const DXGK_QUERYPAGETABLELEVELDESCIN *)pQueryAdapterInfo->pInputData;
        if (in->LevelIndex >= ANE_MCDM_PT_LEVELS) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        DXGK_PAGE_TABLE_LEVEL_DESC *desc =
            (DXGK_PAGE_TABLE_LEVEL_DESC *)pQueryAdapterInfo->pOutputData;
        RtlZeroMemory(desc, pQueryAdapterInfo->OutputDataSize);
        /* 12-bit 4 KiB base + 13 + 11 + 3 = 39-bit VA (proven on Windows 26200) */
        desc->PageTableIndexBitCount = (in->LevelIndex == 0u) ? 13u :
                                       (in->LevelIndex == 1u) ? 11u : 3u;
        desc->PageTableSizeInBytes = ANE_MCDM_PAGE_SIZE_16K;
        desc->PageTableAlignmentInBytes = ANE_MCDM_PAGE_SIZE_16K;
        desc->PageTableSegmentId = ANE_MCDM_SEGMENT_APERTURE;
        desc->PagingProcessPageTableSegmentId = ANE_MCDM_SEGMENT_APERTURE;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_PHYSICALADAPTERCAPS: {
        if (!pQueryAdapterInfo->pInputData ||
            pQueryAdapterInfo->InputDataSize < sizeof(DXGK_QUERYPHYSICALADAPTERCAPSIN) ||
            pQueryAdapterInfo->OutputDataSize < ANE_PHYSICAL_ADAPTER_CAPS_MIN_BYTES) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        const DXGK_QUERYPHYSICALADAPTERCAPSIN *in =
            (const DXGK_QUERYPHYSICALADAPTERCAPSIN *)pQueryAdapterInfo->pInputData;
        if (in->PhysicalAdapterIndex != 0u) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        DXGK_PHYSICALADAPTERCAPS *pac = (DXGK_PHYSICALADAPTERCAPS *)pQueryAdapterInfo->pOutputData;
        RtlZeroMemory(pac, pQueryAdapterInfo->OutputDataSize);
        pac->NumExecutionNodes = (WORD)ANE_MCDM_NODE_COUNT;
        pac->PagingNodeIndex = (WORD)ANE_MCDM_NODE_NEURAL;
        pac->DxgkPhysicalAdapterHandle = a->DxgkInterface.DeviceHandle;
        pac->Flags.GpuMmuSupported = 1u;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
        if (pQueryAdapterInfo->OutputDataSize < sizeof(UINT)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        *(UINT *)pQueryAdapterInfo->pOutputData = 0u;
        status = STATUS_SUCCESS;
        break;

    case DXGKQAITYPE_HISTORYBUFFERPRECISION: {
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGKARG_HISTORYBUFFERPRECISION) ||
            (pQueryAdapterInfo->OutputDataSize % sizeof(DXGKARG_HISTORYBUFFERPRECISION)) != 0u) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DXGKARG_HISTORYBUFFERPRECISION *prec =
            (DXGKARG_HISTORYBUFFERPRECISION *)pQueryAdapterInfo->pOutputData;
        UINT cnt = pQueryAdapterInfo->OutputDataSize / (UINT)sizeof(DXGKARG_HISTORYBUFFERPRECISION);
        for (UINT i = 0; i < cnt; ++i)
            prec[i].PrecisionBits = 64u;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_64BITONLYCAPS: {
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_64_BIT_ONLY_CAPS)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DXGK_64_BIT_ONLY_CAPS *c64 = (DXGK_64_BIT_ONLY_CAPS *)pQueryAdapterInfo->pOutputData;
        RtlZeroMemory(c64, pQueryAdapterInfo->OutputDataSize);
        c64->SupportsOnly64Bit = 1u;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_NODEPERFDATA: {
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_NODE_PERFDATA)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DXGK_NODE_PERFDATA *pd = (DXGK_NODE_PERFDATA *)pQueryAdapterInfo->pOutputData;
        RtlZeroMemory(pd, pQueryAdapterInfo->OutputDataSize);
        pd->Frequency = 1400000000ULL;
        pd->MaxFrequency = 1400000000ULL;
        pd->MaxFrequencyOC = 1400000000ULL;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_ADAPTERPERFDATA: {
        SIZE_T minBytes = FIELD_OFFSET(DXGK_ADAPTER_PERFDATA, PowerStateOverride) + sizeof(UCHAR);
        if (pQueryAdapterInfo->OutputDataSize < minBytes) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DXGK_ADAPTER_PERFDATA *apd = (DXGK_ADAPTER_PERFDATA *)pQueryAdapterInfo->pOutputData;
        RtlZeroMemory(apd, pQueryAdapterInfo->OutputDataSize);
        apd->Temperature = AneDieTempDeciC();
        apd->PowerStateOverride = 1u;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_ADAPTERPERFDATA_CAPS: {
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_ADAPTER_PERFDATACAPS)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DXGK_ADAPTER_PERFDATACAPS *caps = (DXGK_ADAPTER_PERFDATACAPS *)pQueryAdapterInfo->pOutputData;
        RtlZeroMemory(caps, pQueryAdapterInfo->OutputDataSize);
        caps->TemperatureMax = 1050u;
        caps->TemperatureWarning = 900u;
        status = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_GPUVERSION: {
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_GPUVERSION)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DXGK_GPUVERSION *ver = (DXGK_GPUVERSION *)pQueryAdapterInfo->pOutputData;
        RtlZeroMemory(ver, pQueryAdapterInfo->OutputDataSize);
        const WCHAR *bios = L"Apple H17 RTKit";
        const WCHAR *arch = L"Apple M5 ANE (T8142 H17)";
        AneHwGetVersionStrings(a->Hw, &bios, &arch);
        SIZE_T biosBytes = (wcslen(bios) + 1u) * sizeof(WCHAR);
        SIZE_T archBytes = (wcslen(arch) + 1u) * sizeof(WCHAR);
        if (biosBytes > sizeof(ver->BiosVersion))
            biosBytes = sizeof(ver->BiosVersion);
        if (archBytes > sizeof(ver->GpuArchitecture))
            archBytes = sizeof(ver->GpuArchitecture);
        RtlCopyMemory(ver->BiosVersion, bios, biosBytes);
        RtlCopyMemory(ver->GpuArchitecture, arch, archBytes);
        status = STATUS_SUCCESS;
        break;
    }

    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    InterlockedExchange(&a->LastQaiType, (LONG)qtype);
    InterlockedExchange(&a->LastQaiStatus, (LONG)status);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        AneDiagWriteDword(&a->ServiceRegPath, L"LastQaiType", qtype);
        AneDiagWriteDword(&a->ServiceRegPath, L"LastQaiStatus", (ULONG)status);
        AneDiagWriteDword(&a->ServiceRegPath, L"QaiMaskLo", (ULONG)(a->QaiMask & 0xffffffffULL));
        AneDiagWriteDword(&a->ServiceRegPath, L"QaiMaskHi", (ULONG)((ULONGLONG)a->QaiMask >> 32));
    }
    return status;
}

/* --------------------------------------------------------- Process / Device / Context */

static NTSTATUS
AneDdiCreateProcess(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_CREATEPROCESS *pArgs)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)hAdapter;
    if (!a || !pArgs)
        return STATUS_INVALID_PARAMETER;

    ANE_MCDM_PROCESS *proc = (ANE_MCDM_PROCESS *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(ANE_MCDM_PROCESS), ANE_MCDM_POOL_TAG);
    if (!proc)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(proc, sizeof(*proc));
    proc->Adapter = a;
    proc->DxgkProcess = pArgs->hDxgkProcess;
    pArgs->hKmdProcess = proc;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiDestroyProcess(_In_ CONST HANDLE hAdapter, _In_ HANDLE hKmdProcess)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (hKmdProcess)
        ExFreePoolWithTag(hKmdProcess, ANE_MCDM_POOL_TAG);
    return STATUS_SUCCESS;
}

static SIZE_T
AneDdiGetRootPageTableSize(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_GETROOTPAGETABLESIZE *pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pArgs)
        return 0u;
    pArgs->NumberOfPte = 8u;
    return ANE_MCDM_PAGE_SIZE_16K;
}

static VOID
AneDdiSetRootPageTable(_In_ CONST HANDLE hAdapter,
                       _In_ CONST DXGKARG_SETROOTPAGETABLE *pSetPageTable)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (pSetPageTable && pSetPageTable->hContext) {
        ANE_MCDM_CONTEXT *ctx = (ANE_MCDM_CONTEXT *)pSetPageTable->hContext;
        if (ctx->Device && ctx->Device->Process)
            ctx->Device->Process->RootPageTableOffset = pSetPageTable->Address.SegmentOffset;
    }
}

static NTSTATUS
AneDdiCreateDevice(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_CREATEDEVICE *pCreateDevice)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)hAdapter;
    if (!a || !pCreateDevice)
        return STATUS_INVALID_PARAMETER;

    ANE_MCDM_DEVICE *dev = (ANE_MCDM_DEVICE *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(ANE_MCDM_DEVICE), ANE_MCDM_POOL_TAG);
    if (!dev)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(dev, sizeof(*dev));
    dev->Adapter = a;
    dev->DxgkDevice = pCreateDevice->hDevice;
    dev->Process = (ANE_MCDM_PROCESS *)pCreateDevice->hKmdProcess;
    dev->SystemDevice = pCreateDevice->Flags.SystemDevice ? TRUE : FALSE;

    pCreateDevice->hDevice = dev;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiDestroyDevice(_In_ CONST HANDLE hDevice)
{
    if (hDevice)
        ExFreePoolWithTag(hDevice, ANE_MCDM_POOL_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiCreateContext(_In_ CONST HANDLE hDevice, _Inout_ DXGKARG_CREATECONTEXT *pCreateContext)
{
    ANE_MCDM_DEVICE *dev = (ANE_MCDM_DEVICE *)hDevice;
    if (!dev || !pCreateContext)
        return STATUS_INVALID_PARAMETER;
    if (pCreateContext->NodeOrdinal >= ANE_MCDM_NODE_COUNT)
        return STATUS_INVALID_PARAMETER;

    ANE_MCDM_CONTEXT *ctx = (ANE_MCDM_CONTEXT *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(ANE_MCDM_CONTEXT), ANE_MCDM_POOL_TAG);
    if (!ctx)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = dev;
    ctx->NodeOrdinal = pCreateContext->NodeOrdinal;
    ctx->SystemContext = pCreateContext->Flags.SystemContext ? TRUE : FALSE;

    RtlZeroMemory(&pCreateContext->ContextInfo, sizeof(pCreateContext->ContextInfo));
    pCreateContext->ContextInfo.DmaBufferSize = ANE_MCDM_DMA_BUF_SIZE;
    pCreateContext->ContextInfo.DmaBufferSegmentSet = ANE_MCDM_SEGMENT_SET;
    pCreateContext->ContextInfo.DmaBufferPrivateDataSize = (UINT)sizeof(ANE_SUBMIT_EXEC_REQ);
    pCreateContext->ContextInfo.AllocationListSize = 16u;
    pCreateContext->ContextInfo.PatchLocationListSize = 0u;
    pCreateContext->ContextInfo.Caps.NoPatchingRequired = 1u;
    pCreateContext->ContextInfo.PagingCompanionNodeId = ANE_MCDM_NODE_NEURAL;

    pCreateContext->hContext = ctx;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiDestroyContext(_In_ CONST HANDLE hContext)
{
    if (hContext)
        ExFreePoolWithTag(hContext, ANE_MCDM_POOL_TAG);
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- Allocations & Paging */

static NTSTATUS
AneDdiCreateAllocation(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_CREATEALLOCATION *pCreateAllocation)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)hAdapter;
    if (!a || !pCreateAllocation)
        return STATUS_INVALID_PARAMETER;

    for (UINT i = 0; i < pCreateAllocation->NumAllocations; ++i) {
        DXGK_ALLOCATIONINFO *info = &pCreateAllocation->pAllocationInfo[i];
        SIZE_T sz = info->Size;
        if (sz < ANE_MCDM_DMA_BUF_SIZE)
            sz = ANE_MCDM_DMA_BUF_SIZE;
        sz = (sz + (ANE_MCDM_DMA_BUF_SIZE - 1u)) & ~((SIZE_T)ANE_MCDM_DMA_BUF_SIZE - 1u);

        ANE_MCDM_ALLOCATION *alloc = (ANE_MCDM_ALLOCATION *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(ANE_MCDM_ALLOCATION), ANE_MCDM_POOL_TAG);
        if (!alloc) {
            for (UINT j = 0; j < i; ++j) {
                if (pCreateAllocation->pAllocationInfo[j].hAllocation) {
                    ExFreePoolWithTag(pCreateAllocation->pAllocationInfo[j].hAllocation, ANE_MCDM_POOL_TAG);
                    pCreateAllocation->pAllocationInfo[j].hAllocation = NULL;
                }
            }
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        alloc->Adapter = a;
        alloc->Size = sz;

        info->Alignment = ANE_MCDM_DMA_BUF_SIZE;
        info->Size = sz;
        info->PitchAlignedSize = 0u;
        info->HintedBank.Value = 0u;
        info->PreferredSegment.Value = 0u;
        info->PreferredSegment.SegmentId0 = ANE_MCDM_SEGMENT_APERTURE;
        info->SupportedReadSegmentSet = ANE_MCDM_SEGMENT_SET;
        info->SupportedWriteSegmentSet = ANE_MCDM_SEGMENT_SET;
        info->EvictionSegmentSet = 0u;
        info->MaximumRenamingListLength = 0u;
        info->hAllocation = alloc;
        info->Flags.Value = 0u;
        info->Flags.CpuVisible = 1u;
    }

    if (pCreateAllocation->Flags.Resource && pCreateAllocation->hResource == NULL)
        pCreateAllocation->hResource = (HANDLE)(ULONG_PTR)1u;

    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiDestroyAllocation(_In_ CONST HANDLE hAdapter,
                        _In_ CONST DXGKARG_DESTROYALLOCATION *pDestroyAllocation)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pDestroyAllocation)
        return STATUS_INVALID_PARAMETER;

    for (UINT i = 0; i < pDestroyAllocation->NumAllocations; ++i) {
        if (pDestroyAllocation->pAllocationList[i])
            ExFreePoolWithTag(pDestroyAllocation->pAllocationList[i], ANE_MCDM_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiDescribeAllocation(_In_ CONST HANDLE hAdapter,
                         _Inout_ DXGKARG_DESCRIBEALLOCATION *pDescribeAllocation)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pDescribeAllocation)
        return STATUS_INVALID_PARAMETER;
    pDescribeAllocation->Width = 1u;
    pDescribeAllocation->Height = 1u;
    pDescribeAllocation->Format = D3DDDIFMT_UNKNOWN;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiGetStandardAllocationDriverData(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pArgs)
        return STATUS_INVALID_PARAMETER;
    pArgs->AllocationPrivateDriverDataSize = 0u;
    pArgs->ResourcePrivateDriverDataSize = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiOpenAllocation(_In_ CONST HANDLE hDevice, _In_ CONST DXGKARG_OPENALLOCATION *pOpenAllocation)
{
    UNREFERENCED_PARAMETER(hDevice);
    if (!pOpenAllocation)
        return STATUS_INVALID_PARAMETER;
    for (UINT i = 0; i < pOpenAllocation->NumAllocations; ++i) {
        pOpenAllocation->pOpenAllocation[i].hDeviceSpecificAllocation =
            (HANDLE)(ULONG_PTR)pOpenAllocation->pOpenAllocation[i].hAllocation;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiCloseAllocation(_In_ CONST HANDLE hDevice, _In_ CONST DXGKARG_CLOSEALLOCATION *pCloseAllocation)
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pCloseAllocation);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiValidateUpdateAllocationProperty(
    _In_ CONST HANDLE hAdapter,
    IN_CONST_PDXGKARG_VALIDATEUPDATEALLOCPROPERTY pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArgs);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiBuildPagingBuffer(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_BUILDPAGINGBUFFER *pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pArgs)
        return STATUS_INVALID_PARAMETER;

    /* CPU-virtual page tables & UMA aperture mappings need no hardware DMA packets.
     * Leaving pDmaBuffer unchanged tells VidMm the paging operation completed inline. */
    switch (pArgs->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
    case DXGK_OPERATION_FLUSH_TLB:
    case DXGK_OPERATION_FILL:
    case DXGK_OPERATION_TRANSFER:
    case DXGK_OPERATION_VIRTUAL_FILL:
    case DXGK_OPERATION_VIRTUAL_TRANSFER:
    case DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES:
    case DXGK_OPERATION_DISCARD_CONTENT:
    case DXGK_OPERATION_NOTIFY_RESIDENCY:
        return STATUS_SUCCESS;
    default:
        return STATUS_SUCCESS;
    }
}

/* --------------------------------------------------------- Execution & Escape */

static NTSTATUS
AneDdiRender(_In_ CONST HANDLE hContext, _Inout_ DXGKARG_RENDER *pRender)
{
    UNREFERENCED_PARAMETER(hContext);
    if (!pRender)
        return STATUS_INVALID_PARAMETER;

    if (pRender->pDmaBufferPrivateData &&
        pRender->DmaBufferPrivateDataSize >= sizeof(ANE_SUBMIT_EXEC_REQ)) {
        RtlZeroMemory(pRender->pDmaBufferPrivateData, sizeof(ANE_SUBMIT_EXEC_REQ));
        if (pRender->pCommand && pRender->CommandLength >= sizeof(ANE_SUBMIT_EXEC_REQ)) {
            RtlCopyMemory(pRender->pDmaBufferPrivateData, pRender->pCommand,
                          sizeof(ANE_SUBMIT_EXEC_REQ));
        }
    }

    /* Emit a 4-byte command token so VidSch submits this packet to Node 0 */
    if (pRender->pDmaBuffer && pRender->DmaSize >= 4u) {
        *(UINT32 *)pRender->pDmaBuffer = ANE_SUBMIT_MAGIC;
        pRender->pDmaBuffer = (PUCHAR)pRender->pDmaBuffer + 4u;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiPatch(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_PATCH *pPatch)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pPatch);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiSubmitCommand(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SUBMITCOMMAND *pSubmitCommand)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)hAdapter;
    if (!a || !pSubmitCommand)
        return STATUS_INVALID_PARAMETER;

    const ANE_SUBMIT_EXEC_REQ *req = NULL;
    if (pSubmitCommand->pDmaBufferPrivateData &&
        pSubmitCommand->DmaBufferPrivateDataSize >= sizeof(ANE_SUBMIT_EXEC_REQ)) {
        const ANE_SUBMIT_EXEC_REQ *cand =
            (const ANE_SUBMIT_EXEC_REQ *)pSubmitCommand->pDmaBufferPrivateData;
        if (cand->Magic == ANE_SUBMIT_MAGIC)
            req = cand;
    }

    AneMcdmQueueWork(a, pSubmitCommand->NodeOrdinal, pSubmitCommand->SubmissionFenceId, req);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiSubmitCommandVirtual(_In_ CONST HANDLE hAdapter,
                           _In_ CONST DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)hAdapter;
    if (!a || !pSubmitCommand)
        return STATUS_INVALID_PARAMETER;

    const ANE_SUBMIT_EXEC_REQ *req = NULL;
    if (pSubmitCommand->pDmaBufferPrivateData &&
        pSubmitCommand->DmaBufferPrivateDataSize >= sizeof(ANE_SUBMIT_EXEC_REQ)) {
        const ANE_SUBMIT_EXEC_REQ *cand =
            (const ANE_SUBMIT_EXEC_REQ *)pSubmitCommand->pDmaBufferPrivateData;
        if (cand->Magic == ANE_SUBMIT_MAGIC)
            req = cand;
    }

    AneMcdmQueueWork(a, pSubmitCommand->NodeOrdinal, pSubmitCommand->SubmissionFenceId, req);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiPreemptCommand(_In_ CONST HANDLE hAdapter,
                     _In_ CONST DXGKARG_PREEMPTCOMMAND *pPreemptCommand)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)hAdapter;
    if (!a || !pPreemptCommand)
        return STATUS_INVALID_PARAMETER;

    ANE_SYNC_NOTIFY_CTX ctx;
    RtlZeroMemory(&ctx, sizeof(ctx));
    ctx.Adapter = a;
    ctx.Data.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    ctx.Data.DmaPreempted.PreemptionFenceId = pPreemptCommand->PreemptionFenceId;
    ctx.Data.DmaPreempted.NodeOrdinal = pPreemptCommand->NodeOrdinal;
    ctx.Data.DmaPreempted.EngineOrdinal = 0u;
    ctx.Data.DmaPreempted.LastCompletedFenceId =
        (UINT)InterlockedCompareExchange(&a->LastCompletedFence, 0, 0);

    BOOLEAN cbRet = FALSE;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    if (a->HasInterrupt && a->DxgkInterface.DxgkCbSynchronizeExecution) {
        st = a->DxgkInterface.DxgkCbSynchronizeExecution(
            a->DxgkInterface.DeviceHandle, AneSyncNotifyCallback, &ctx, 0u, &cbRet);
    }
    if (!NT_SUCCESS(st) || !cbRet) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&a->NotifyLock, &oldIrql);
        (VOID)AneSyncNotifyCallback(&ctx);
        KeReleaseSpinLock(&a->NotifyLock, oldIrql);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiQueryCurrentFence(_In_ CONST HANDLE hAdapter,
                        _Inout_ DXGKARG_QUERYCURRENTFENCE *pCurrentFence)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)hAdapter;
    if (!a || !pCurrentFence)
        return STATUS_INVALID_PARAMETER;
    pCurrentFence->CurrentFence = (UINT)InterlockedCompareExchange(&a->LastCompletedFence, 0, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiEscape(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_ESCAPE *pEscape)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)hAdapter;
    if (!a || !pEscape || !pEscape->pPrivateDriverData ||
        pEscape->PrivateDriverDataSize < sizeof(ANE_ESCAPE_HEADER))
        return STATUS_INVALID_PARAMETER;

    ANE_ESCAPE_HEADER *hdr = (ANE_ESCAPE_HEADER *)pEscape->pPrivateDriverData;
    if (hdr->Magic != ANE_ESCAPE_MAGIC)
        return STATUS_INVALID_PARAMETER;

    UINT32 avail = pEscape->PrivateDriverDataSize - (UINT32)sizeof(ANE_ESCAPE_HEADER);
    if (hdr->InSize > avail || hdr->OutSize > avail)
        return STATUS_INVALID_BUFFER_SIZE;

    InterlockedIncrement(&a->EscapeCount);

    PUCHAR payload = (PUCHAR)(hdr + 1);
    PVOID inCopy = NULL;
    if (hdr->InSize > 0u) {
        inCopy = ExAllocatePool2(POOL_FLAG_NON_PAGED, hdr->InSize, ANE_MCDM_POOL_TAG);
        if (!inCopy) {
            hdr->Status = (int32_t)STATUS_INSUFFICIENT_RESOURCES;
            hdr->OutWritten = 0u;
            return STATUS_SUCCESS;
        }
        RtlCopyMemory(inCopy, payload, hdr->InSize);
    }

    uint32_t outWritten = 0u;
    NTSTATUS st = AneHwDispatch(a->Hw, hdr->IoControlCode,
                                inCopy, hdr->InSize,
                                hdr->OutSize ? payload : NULL, hdr->OutSize,
                                &outWritten);
    if (inCopy)
        ExFreePoolWithTag(inCopy, ANE_MCDM_POOL_TAG);

    hdr->Status = (int32_t)st;
    hdr->OutWritten = outWritten;
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- Node Metadata & TDR */

static NTSTATUS
AneDdiGetNodeMetadata(_In_ CONST HANDLE hAdapter, _In_ UINT NodeOrdinal,
                      _Out_ DXGKARG_GETNODEMETADATA *pGetNodeMetadata)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pGetNodeMetadata || NodeOrdinal >= ANE_MCDM_NODE_COUNT)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(pGetNodeMetadata, sizeof(*pGetNodeMetadata));
    pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_OTHER;
    pGetNodeMetadata->GpuMmuSupported = TRUE;
    pGetNodeMetadata->IoMmuSupported = FALSE;
    static const WCHAR kEngineName[] = L"Neural Engine";
    RtlCopyMemory(pGetNodeMetadata->FriendlyName, kEngineName, sizeof(kEngineName));
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiQueryEngineStatus(_In_ CONST HANDLE hAdapter,
                        _Inout_ DXGKARG_QUERYENGINESTATUS *pQueryEngineStatus)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pQueryEngineStatus)
        return STATUS_INVALID_PARAMETER;
    pQueryEngineStatus->EngineStatus.Responsive = 1u;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiQueryDependentEngineGroup(_In_ CONST HANDLE hAdapter,
                                _Inout_ DXGKARG_QUERYDEPENDENTENGINEGROUP *pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pArgs)
        return STATUS_INVALID_PARAMETER;
    pArgs->DependentNodeOrdinalMask = (1ULL << pArgs->NodeOrdinal);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiResetEngine(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_RESETENGINE *pResetEngine)
{
    ANE_MCDM_ADAPTER *a = (ANE_MCDM_ADAPTER *)hAdapter;
    if (!a || !pResetEngine)
        return STATUS_INVALID_PARAMETER;
    pResetEngine->LastAbortedFenceId =
        (UINT)InterlockedCompareExchange(&a->LastSubmittedFence, 0, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiResetFromTimeout(_In_ CONST HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiRestartFromTimeout(_In_ CONST HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiCalibrateGpuClock(_In_ CONST HANDLE hAdapter, _In_ UINT32 NodeOrdinal,
                        _In_ UINT32 EngineOrdinal, _Out_ DXGKARG_CALIBRATEGPUCLOCK *pClockCalib)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(NodeOrdinal);
    UNREFERENCED_PARAMETER(EngineOrdinal);
    if (!pClockCalib)
        return STATUS_INVALID_PARAMETER;
    LARGE_INTEGER freq;
    LARGE_INTEGER now = KeQueryPerformanceCounter(&freq);
    pClockCalib->GpuClockCounter = (ULONGLONG)now.QuadPart;
    pClockCalib->CpuClockCounter = (ULONGLONG)now.QuadPart;
    pClockCalib->Flags.Value = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiFormatHistoryBuffer(_In_ CONST HANDLE hContext,
                          _Inout_ DXGKARG_FORMATHISTORYBUFFER *pFormatData)
{
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(pFormatData);
    return STATUS_SUCCESS;
}

static VOID
AneDdiSetStablePowerState(_In_ CONST HANDLE hAdapter,
                          _In_ CONST DXGKARG_SETSTABLEPOWERSTATE *pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArgs);
}

static NTSTATUS
AneDdiSetVirtualMachineData(_In_ CONST HANDLE hAdapter,
                            _In_ CONST DXGKARG_SETVIRTUALMACHINEDATA *pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArgs);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiCollectDiagnosticInfo(_In_ PDEVICE_OBJECT PhysicalDeviceObject,
                            _Inout_ DXGKARG_COLLECTDIAGNOSTICINFO *pCollectDiagnosticInfo)
{
    UNREFERENCED_PARAMETER(PhysicalDeviceObject);
    if (pCollectDiagnosticInfo)
        pCollectDiagnosticInfo->BufferSizeOut = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiSaveMemoryForHotUpdate(_In_ CONST HANDLE hAdapter,
                             _In_ CONST DXGKARG_SAVEMEMORYFORHOTUPDATE *pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArgs);
    return STATUS_SUCCESS;
}

static NTSTATUS
AneDdiRestoreMemoryForHotUpdate(_In_ CONST HANDLE hAdapter,
                                _In_ CONST DXGKARG_RESTOREMEMORYFORHOTUPDATE *pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArgs);
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- DriverEntry */

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    if (!DriverObject || !RegistryPath)
        return STATUS_INVALID_PARAMETER;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    if (RegistryPath->Length > 0 && RegistryPath->Length < sizeof(g_ServiceRegBuf)) {
        RtlCopyMemory(g_ServiceRegBuf, RegistryPath->Buffer, RegistryPath->Length);
        g_ServiceRegPath.Buffer = g_ServiceRegBuf;
        g_ServiceRegPath.Length = RegistryPath->Length;
        g_ServiceRegPath.MaximumLength = sizeof(g_ServiceRegBuf);
    }
    AneDiagNote(NULL, 1u, STATUS_PENDING);

    DRIVER_INITIALIZATION_DATA init;
    RtlZeroMemory(&init, sizeof(init));
    init.Version = DXGKDDI_INTERFACE_VERSION_WDDM2_6;

    /* Lifecycle */
    init.DxgkDdiAddDevice = AneDdiAddDevice;
    init.DxgkDdiStartDevice = AneDdiStartDevice;
    init.DxgkDdiStopDevice = AneDdiStopDevice;
    init.DxgkDdiRemoveDevice = AneDdiRemoveDevice;
    init.DxgkDdiUnload = AneDdiUnload;
    init.DxgkDdiDispatchIoRequest = AneDdiDispatchIoRequest;
    init.DxgkDdiInterruptRoutine = AneDdiInterruptRoutine;
    init.DxgkDdiDpcRoutine = AneDdiDpcRoutine;
    init.DxgkDdiQueryChildRelations = AneDdiQueryChildRelations;
    init.DxgkDdiQueryChildStatus = AneDdiQueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = AneDdiQueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = AneDdiSetPowerState;
    init.DxgkDdiNotifyAcpiEvent = AneDdiNotifyAcpiEvent;
    init.DxgkDdiResetDevice = AneDdiResetDevice;
    init.DxgkDdiCollectDbgInfo = AneDdiCollectDbgInfo;
    init.DxgkDdiControlInterrupt = AneDdiControlInterrupt;
    init.DxgkDdiControlInterrupt2 = AneDdiControlInterrupt2;
    init.DxgkDdiQueryAdapterInfo = AneDdiQueryAdapterInfo;
    init.DxgkDdiEscape = AneDdiEscape;

    /* Process, MMU, Device, Context, Allocation, Paging */
    init.DxgkDdiCreateProcess = AneDdiCreateProcess;
    init.DxgkDdiDestroyProcess = AneDdiDestroyProcess;
    init.DxgkDdiGetRootPageTableSize = AneDdiGetRootPageTableSize;
    init.DxgkDdiSetRootPageTable = AneDdiSetRootPageTable;
    init.DxgkDdiCreateDevice = AneDdiCreateDevice;
    init.DxgkDdiDestroyDevice = AneDdiDestroyDevice;
    init.DxgkDdiCreateContext = AneDdiCreateContext;
    init.DxgkDdiDestroyContext = AneDdiDestroyContext;
    init.DxgkDdiCreateAllocation = AneDdiCreateAllocation;
    init.DxgkDdiDestroyAllocation = AneDdiDestroyAllocation;
    init.DxgkDdiDescribeAllocation = AneDdiDescribeAllocation;
    init.DxgkDdiGetStandardAllocationDriverData = AneDdiGetStandardAllocationDriverData;
    init.DxgkDdiOpenAllocation = AneDdiOpenAllocation;
    init.DxgkDdiCloseAllocation = AneDdiCloseAllocation;
    init.DxgkDdiBuildPagingBuffer = AneDdiBuildPagingBuffer;
    init.DxgkDdiValidateUpdateAllocationProperty = AneDdiValidateUpdateAllocationProperty;

    /* Execution, Node Metadata, TDR */
    init.DxgkDdiRender = AneDdiRender;
    init.DxgkDdiPatch = AneDdiPatch;
    init.DxgkDdiSubmitCommand = AneDdiSubmitCommand;
    init.DxgkDdiSubmitCommandVirtual = AneDdiSubmitCommandVirtual;
    init.DxgkDdiPreemptCommand = AneDdiPreemptCommand;
    init.DxgkDdiQueryCurrentFence = AneDdiQueryCurrentFence;
    init.DxgkDdiGetNodeMetadata = AneDdiGetNodeMetadata;
    init.DxgkDdiQueryEngineStatus = AneDdiQueryEngineStatus;
    init.DxgkDdiQueryDependentEngineGroup = AneDdiQueryDependentEngineGroup;
    init.DxgkDdiResetEngine = AneDdiResetEngine;
    init.DxgkDdiResetFromTimeout = AneDdiResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = AneDdiRestartFromTimeout;
    init.DxgkDdiCalibrateGpuClock = AneDdiCalibrateGpuClock;
    init.DxgkDdiFormatHistoryBuffer = AneDdiFormatHistoryBuffer;
    init.DxgkDdiSetStablePowerState = AneDdiSetStablePowerState;
    init.DxgkDdiSetVirtualMachineData = AneDdiSetVirtualMachineData;
    init.DxgkDdiCollectDiagnosticInfo = AneDdiCollectDiagnosticInfo;
    init.DxgkDdiSaveMemoryForHotUpdate = AneDdiSaveMemoryForHotUpdate;
    init.DxgkDdiRestoreMemoryForHotUpdate = AneDdiRestoreMemoryForHotUpdate;

    NTSTATUS st = DxgkInitialize(DriverObject, RegistryPath, &init);
    AneDiagNote(NULL, 2u, st);
    return st;
}
