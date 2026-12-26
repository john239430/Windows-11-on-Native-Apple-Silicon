/* SPDX-License-Identifier: MIT */
#include "CentauriPlatformWdf.h"

static NTSTATUS Status(int Result) {
    switch(Result) {
    case CEN_OK: return STATUS_SUCCESS;
    case CEN_ARGUMENT: return STATUS_INVALID_PARAMETER;
    case CEN_IDENTITY: return STATUS_DEVICE_CONFIGURATION_ERROR;
    case CEN_MEMORY: case CEN_CAPACITY: return STATUS_INSUFFICIENT_RESOURCES;
    case CEN_TIMEOUT: return STATUS_IO_TIMEOUT;
    case CEN_FIRMWARE: return STATUS_INVALID_IMAGE_HASH;
    case CEN_PROTOCOL: return STATUS_DEVICE_PROTOCOL_ERROR;
    case CEN_QUARANTINED: return STATUS_DEVICE_HARDWARE_ERROR;
    case CEN_STATE: return STATUS_DEVICE_NOT_READY;
    default: return STATUS_IO_DEVICE_ERROR;
    }
}
static VOID Reference(PVOID Context) {
    CEN_PLATFORM_PROVIDER *p=Context;
    WdfObjectReference(p->Owner);
    InterlockedIncrement(&p->References);
}
static VOID Dereference(PVOID Context) {
    CEN_PLATFORM_PROVIDER *p=Context;
    InterlockedDecrement(&p->References);
    WdfObjectDereference(p->Owner);
}
static BOOLEAN LeaseValid(CEN_PROVIDER_LEASE *Lease) {
    return Lease && Lease->Provider && Lease->Function>=1 && Lease->Function<=2 &&
        Lease==&Lease->Provider->Leases[Lease->Function-1] && Lease->Live;
}
static NTSTATUS Acquire(PVOID Context,WDFDEVICE Device,ULONG Function,PVOID *Lease) {
    CEN_PLATFORM_PROVIDER *p=Context;NTSTATUS result;BOOLEAN reuse=FALSE;
    if(!p || !Device || !Lease || Function<1 || Function>2)return STATUS_INVALID_PARAMETER;
    *Lease=NULL;
    if(WdfDeviceWdmGetPhysicalDevice(Device)!=p->RadioPdo[Function-1])return STATUS_NO_SUCH_DEVICE;
    WdfWaitLockAcquire(p->Lock,NULL);
    result=p->Closing?STATUS_DELETE_PENDING:Status(cen_core_acquire(&p->Core,Function));
    if(NT_SUCCESS(result)) {p->Leases[Function-1].Live=TRUE;*Lease=&p->Leases[Function-1];}
    /* The firmware takes one IPC start per load, so a radio that is disabled and
     * enabled, restarted or given a new driver cannot start again until the
     * owner reloads the firmware. Without this it stayed at Code 10 until a
     * reboot. This start still fails; the owner's restart enumerates both
     * radios again. Any phase: a function that could not be quieted when its
     * last driver left has put the core in CEN_FAILED, and only the owner's
     * restart clears that too. A network key may have been staged: no crash
     * capture. */
    else reuse=!p->Closing && (p->Core.used&(1u<<Function))!=0;
    p->LastStatus=result;WdfWaitLockRelease(p->Lock);
    if(reuse && p->Recover)p->Recover(p->RecoverContext,Function,CEN_RECOVERY_REUSE,FALSE);
    return result;
}
static NTSTATUS Allocate(PVOID Lease,SIZE_T Length,SIZE_T Alignment,CEN_DMA *Buffer) {
    CEN_PROVIDER_LEASE *l=Lease;CEN_PLATFORM_PROVIDER *p;struct cen_dma dma;NTSTATUS result;
    if(!LeaseValid(l) || !Buffer || !Alignment || Alignment>CEN_CORE_PAGE ||
       (Alignment&(Alignment-1)))return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Buffer,sizeof(*Buffer));p=l->Provider;
    WdfWaitLockAcquire(p->Lock,NULL);
    result=Status(cen_core_allocate(&p->Core,l->Function,Length,&dma));
    if(NT_SUCCESS(result)) {
        Buffer->Va=dma.va;Buffer->DeviceAddress=dma.iova;Buffer->Length=dma.size;
        Buffer->Token=(PVOID)(ULONG_PTR)dma.token;
    }
    p->LastStatus=result;WdfWaitLockRelease(p->Lock);return result;
}
static BOOLEAN Quiesce(PVOID Lease) {
    CEN_PROVIDER_LEASE *l=Lease;CEN_PLATFORM_PROVIDER *p;NTSTATUS result;
    if(!LeaseValid(l))return FALSE;p=l->Provider;
    WdfWaitLockAcquire(p->Lock,NULL);result=Status(cen_core_quiesce(&p->Core,l->Function));
    p->LastStatus=result;WdfWaitLockRelease(p->Lock);return NT_SUCCESS(result);
}
static VOID Free(PVOID Lease,CEN_DMA *Buffer) {
    CEN_PROVIDER_LEASE *l=Lease;CEN_PLATFORM_PROVIDER *p;unsigned i;NTSTATUS result=STATUS_INVALID_PARAMETER;
    if(!LeaseValid(l) || !Buffer)return;p=l->Provider;
    WdfWaitLockAcquire(p->Lock,NULL);
    for(i=0;i<CEN_CORE_SLOTS;i++) {
        struct cen_slot *s=&p->Core.slots[i];
        if(s->token==(UINT64)(ULONG_PTR)Buffer->Token && s->owner==l->Function &&
           s->memory.va==Buffer->Va && s->memory.size==Buffer->Length &&
           p->Core.config.iova_base+(UINT64)s->page*CEN_CORE_PAGE==Buffer->DeviceAddress) {
            result=Status(cen_core_free(&p->Core,l->Function,s->token));
            if(NT_SUCCESS(result))RtlZeroMemory(Buffer,sizeof(*Buffer));
            break;
        }
    }
    p->LastStatus=result;WdfWaitLockRelease(p->Lock);
}
static VOID Release(PVOID Lease) {
    CEN_PROVIDER_LEASE *l=Lease;CEN_PLATFORM_PROVIDER *p;NTSTATUS result;
    if(!LeaseValid(l))return;p=l->Provider;
    WdfWaitLockAcquire(p->Lock,NULL);result=Status(cen_core_release(&p->Core,l->Function));
    if(NT_SUCCESS(result))l->Live=FALSE;
    p->LastStatus=result;WdfWaitLockRelease(p->Lock);
}

static VOID RequestRecovery(PVOID Lease,ULONG Reason,BOOLEAN CaptureCrash) {
    CEN_PROVIDER_LEASE *l=Lease;CEN_PLATFORM_PROVIDER *p;
    if(!LeaseValid(l))return;p=l->Provider;
    if(p->Closing || !p->Recover)return;
    p->Recover(p->RecoverContext,l->Function,Reason,CaptureCrash);
}

NTSTATUS CenPlatformProviderInitialize(CEN_PLATFORM_PROVIDER *p,WDFOBJECT Owner,WDFWAITLOCK Lock,
    const struct cen_host *Host,const struct cen_config *Config) {
    unsigned i;NTSTATUS result;
    PAGED_CODE();
    if(!p || !Owner || !Lock || p->Owner)
        return STATUS_INVALID_PARAMETER;
    /* Keep this context and the caller-owned transport alive even if boot fails. */
    p->Owner=Owner;p->Lock=Lock;p->OwnerHeld=TRUE;
    WdfObjectReference(Owner);
    for(i=0;i<2;i++){p->Leases[i].Provider=p;p->Leases[i].Function=i+1;}
    WdfWaitLockAcquire(Lock,NULL);result=Status(cen_core_init(&p->Core,Host,Config));
    p->LastStatus=result;WdfWaitLockRelease(Lock);return result;
}
NTSTATUS CenPlatformProviderBoot(CEN_PLATFORM_PROVIDER *p,const VOID *Firmware,SIZE_T Length) {
    NTSTATUS result;PAGED_CODE();
    if(!p || !p->OwnerHeld || p->Closing)return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(p->Lock,NULL);result=Status(cen_core_boot(&p->Core,Firmware,Length));
    p->LastStatus=result;WdfWaitLockRelease(p->Lock);return result;
}
NTSTATUS CenPlatformProviderBindRadio(CEN_PLATFORM_PROVIDER *p,ULONG Function,PDEVICE_OBJECT Pdo) {
    NTSTATUS result=STATUS_INVALID_DEVICE_STATE;PAGED_CODE();
    if(!p || !p->OwnerHeld || !Pdo || Function<1 || Function>2)return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(p->Lock,NULL);
    if(!p->Closing && p->Core.phase==CEN_READY && !p->RadioPdo[Function-1] &&
       Pdo!=p->RadioPdo[2-Function]) {
        ObReferenceObject(Pdo);p->RadioPdo[Function-1]=Pdo;result=STATUS_SUCCESS;
    }
    WdfWaitLockRelease(p->Lock);return result;
}
NTSTATUS CenPlatformProviderDescribe(CEN_PLATFORM_PROVIDER *p,CEN_PLATFORM_INTERFACE *Interface) {
    PAGED_CODE();
    if(!p || !Interface || !p->OwnerHeld)return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(p->Lock,NULL);
    if(p->Closing || p->Core.phase!=CEN_READY || !p->RadioPdo[0] || !p->RadioPdo[1]) {
        WdfWaitLockRelease(p->Lock);return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(Interface,sizeof(*Interface));
    Interface->Header.Size=sizeof(*Interface);Interface->Header.Version=CEN_PLATFORM_VERSION;
    Interface->Header.Context=p;Interface->Header.InterfaceReference=Reference;Interface->Header.InterfaceDereference=Dereference;
    Interface->ChipId=p->Core.config.chip;Interface->BoardId=p->Core.config.chip==0x6050?p->Core.config.board:(p->Core.config.chip==0x8152?804:(p->Core.config.board==0x26?815:813));Interface->FirmwareProfile=p->Core.config.profile;Interface->FirmwareRevision=p->Core.config.fw_rev;
    Interface->Acquire=Acquire;Interface->Allocate=Allocate;Interface->Quiesce=Quiesce;
    Interface->Free=Free;Interface->Release=Release;Interface->RequestRecovery=RequestRecovery;
    WdfWaitLockRelease(p->Lock);return STATUS_SUCCESS;
}
NTSTATUS CenPlatformProviderStop(CEN_PLATFORM_PROVIDER *p) {
    NTSTATUS result;WDFOBJECT owner;PAGED_CODE();
    if(!p || !p->OwnerHeld)return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(p->Lock,NULL);p->Closing=TRUE;
    /* PnP removes consumer stacks before the owner's release, so references
     * still held here belong to consumers whose release was quarantined after a
     * failed function quiesce; they can never call back. Drop them with their
     * leases: the shutdown below quiets the whole device (PERST/clamp) before
     * the DART is disabled and any page is released, and fails closed if not. */
    while(InterlockedCompareExchange(&p->References,0,0)>0) {
        InterlockedDecrement(&p->References);p->AbandonedReferences++;WdfObjectDereference(p->Owner);
    }
    p->AbandonedLeases+=cen_core_abandon_leases(&p->Core);
    if(p->AbandonedLeases){p->Leases[0].Live=FALSE;p->Leases[1].Live=FALSE;}
    if(p->Core.phase==CEN_NEW && !p->Core.tables.va)result=STATUS_SUCCESS;
    else result=Status(cen_core_shutdown(&p->Core));
    p->LastStatus=result;owner=p->Owner;
    if(NT_SUCCESS(result)) {
        if(p->RadioPdo[0])ObDereferenceObject(p->RadioPdo[0]);
        if(p->RadioPdo[1])ObDereferenceObject(p->RadioPdo[1]);
        p->OwnerHeld=FALSE;
    }
    WdfWaitLockRelease(p->Lock);
    if(NT_SUCCESS(result))WdfObjectDereference(owner);
    return result;
}
