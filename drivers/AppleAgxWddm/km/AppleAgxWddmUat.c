/* SPDX-License-Identifier: MIT */
/*
 * NT platform for core/agxw_uat_backend: contiguous 16 KiB TTBR0 roots,
 * firmware handoff serialization, atomic TTBAT publication and ASID TLBI.
 *
 * Nothing here discovers or maps hardware. The aperture stage supplies exact
 * TTBAT/handoff extents; the context-0 stage below then performs the bounded
 * firmware handshake, owns slot zero and enables user-ASID root creation.
 */

#include "AppleAgxWddm.h"

#define AGXW_ARM64_TLBI_ASIDE1OS ARM64_SYSINSTR(1, 0, 8, 1, 2)
#define AGXW_ARM64_TLBI_VMALLE1OS ARM64_SYSINSTR(1, 0, 8, 1, 0)
#define AGXW_KERNEL_UAT_JOURNAL_TAG 'JKWA'
#define AGXW_USER_UAT_STATE_TAG 'SUWA'
#define AGXW_USER_UAT_JOURNAL_TAG 'JUWA'
#define AGXW_USER_UAT_WC_CERTIFICATE_TAG 'CUWA'
#define AGXW_USER_UAT_WC_PAGE_CERTIFICATE_CAPACITY 32768u
#define AGXW_USER_UAT_READ_RANGE_CERTIFICATE_TAG 'RUWA'
/* 1024 exact (va,length) range proofs, 4-way: several full v5 clean vectors
 * (bounded at 256 ranges each) fit with room for chain churn. 32 KiB
 * non-paged per user UAT. */
#define AGXW_USER_UAT_READ_RANGE_CERTIFICATE_CAPACITY 1024u

struct _AGXW_USER_UAT_STATE {
    PAGXW_ADAPTER Adapter;
    HANDLE KmdProcess;
    struct agxw_kernel_uat_ops Ops;
    struct agxw_kernel_uat_mapper Mapper;
    struct agxw_kernel_uat_table_lookup TableLookup;
    uint64_t RootPhysicalAddress;
    uint64_t PageTableMutationGeneration;
    uint64_t QueueReconciledGeneration;
    PAGXW_READ_RETENTION_SNAPSHOT ReadRetentionCache;
    /* Exact native-page topology cache. CPU writes do not stale it. Every
     * consuming submit still orders host writers and executes the WC
     * publication barrier before firmware can observe a replayed page. */
    struct agxw_wc_binding_certificate_key WcPageCertificateKey;
    struct agxw_wc_page_certificate_table WcPageCertificateTable;
    SIZE_T WcPageCertificateBytes;
    BOOLEAN WcPageCertificateKeyValid;
    /* Exact whole-range census proofs (all pages WC direct, none shadow,
     * none unmapped, none writeback). The key adds the adapter-wide
     * allocation-shadow publish generation, so a page that becomes a shadow
     * owner retires every certified range even without a local PTE write. */
    struct agxw_read_range_certificate_key ReadRangeCertificateKey;
    struct agxw_read_range_certificate_table ReadRangeCertificateTable;
    SIZE_T ReadRangeCertificateBytes;
    BOOLEAN ReadRangeCertificateKeyValid;
    ULONG Pasid;
    ULONG ReferenceCount;
    BOOLEAN Configured;
};

static NTSTATUS AgxwUserUatStatus(
    PAGXW_USER_UAT_STATE State, int Result);

static uint64_t AgxwUserUatBindingOwnerGenerationLocked(
    PAGXW_USER_UAT_STATE State)
{
    PAGXW_PROCESS process;

    if (State == NULL || State->Adapter == NULL ||
        State->KmdProcess == NULL)
        return 0u;
    process = (PAGXW_PROCESS)State->KmdProcess;
    if (process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != State->Adapter)
        return 0u;
    return process->DirectBindingGeneration;
}

static VOID AgxwUserUatInvalidateReadRetentionLocked(
    PAGXW_USER_UAT_STATE State)
{
    PAGXW_READ_RETENTION_SNAPSHOT snapshot;

    if (State == NULL || State->Adapter == NULL)
        return;
    snapshot = State->ReadRetentionCache;
    State->ReadRetentionCache = NULL;
    if (snapshot == NULL)
        return;
    if (AgxwDiagnosticsCountersEnabled(State->Adapter)) {
        (VOID)InterlockedIncrement64(
            &State->Adapter->ReadRetentionCacheInvalidations);
    }
    AgxwReadRetentionSnapshotReleaseLocked(State->Adapter, snapshot);
}

static VOID AgxwUserUatInvalidateWcCertificateLocked(
    PAGXW_USER_UAT_STATE State)
{
    BOOLEAN invalidated;

    if (State == NULL || State->Adapter == NULL)
        return;
    invalidated = State->WcPageCertificateKeyValid ||
                  State->WcPageCertificateTable.live != 0u;
    agxw_wc_page_certificate_table_reset(
        &State->WcPageCertificateTable);
    RtlZeroMemory(
        &State->WcPageCertificateKey,
        sizeof(State->WcPageCertificateKey));
    State->WcPageCertificateKeyValid = FALSE;
    if (invalidated &&
        AgxwDiagnosticsCountersEnabled(State->Adapter)) {
        (VOID)InterlockedIncrement64(
            &State->Adapter->WcBindingCertificateInvalidations);
    }
}

static VOID AgxwUserUatInvalidateReadRangeCertificateLocked(
    PAGXW_USER_UAT_STATE State)
{
    BOOLEAN invalidated;

    if (State == NULL || State->Adapter == NULL)
        return;
    invalidated = State->ReadRangeCertificateKeyValid ||
                  State->ReadRangeCertificateTable.live != 0u;
    agxw_read_range_certificate_table_reset(
        &State->ReadRangeCertificateTable);
    RtlZeroMemory(
        &State->ReadRangeCertificateKey,
        sizeof(State->ReadRangeCertificateKey));
    State->ReadRangeCertificateKeyValid = FALSE;
    if (invalidated &&
        AgxwDiagnosticsCountersEnabled(State->Adapter)) {
        (VOID)InterlockedIncrement64(
            &State->Adapter->ReadRangeCertificateInvalidations);
    }
}

#pragma intrinsic(__sys)

static BOOLEAN AgxwUatSharedExtentsValid(const PAGXW_ADAPTER Adapter)
{
    SIZE_T ttbat_required =
        (SIZE_T)NTASI_AGX_UAT_NUM_CONTEXTS *
        sizeof(struct ntasi_agx_uat_slot_ttbs);

    return Adapter != NULL && Adapter->UatTtbat != NULL &&
           Adapter->UatHandoff != NULL &&
           Adapter->UatTtbatLength >= ttbat_required &&
           Adapter->UatHandoffLength >=
               sizeof(struct ntasi_agx_uat_handoff);
}

static int32_t AgxwUatAllocateRoot(
    void *Context,
    uint32_t VmId,
    uint32_t Level,
    struct agxw_uat_page *OutPage)
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS physical;
    PVOID virtual_address;

    AGXW_UNUSED(Context);
    if (VmId > AGXW_VM_MAX_USER_CONTEXTS || Level < 1u || Level > 3u ||
        OutPage == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }

    low.QuadPart = 0;
    high.QuadPart = 0x0000ffffffffffffull;
    boundary.QuadPart = NTASI_AGX_UAT_PAGE_SIZE;
    virtual_address = MmAllocateContiguousMemorySpecifyCache(
        NTASI_AGX_UAT_PAGE_SIZE, low, high, boundary, MmCached);
    if (virtual_address == NULL) {
        return (int32_t)STATUS_INSUFFICIENT_RESOURCES;
    }

    physical = MmGetPhysicalAddress(virtual_address);
    if (physical.QuadPart <= 0 ||
        ((uint64_t)physical.QuadPart &
         (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
        ((uint64_t)physical.QuadPart >> 48) != 0u) {
        MmFreeContiguousMemorySpecifyCache(
            virtual_address, NTASI_AGX_UAT_PAGE_SIZE, MmCached);
        return (int32_t)STATUS_DATATYPE_MISALIGNMENT;
    }

    RtlZeroMemory(virtual_address, NTASI_AGX_UAT_PAGE_SIZE);
    RtlZeroMemory(OutPage, sizeof(*OutPage));
    OutPage->physical_address = (uint64_t)physical.QuadPart;
    OutPage->cpu_cookie = (uint64_t)(ULONG_PTR)virtual_address;
    return 0;
}

static VOID AgxwUatFreeRoot(
    void *Context,
    uint32_t VmId,
    const struct agxw_uat_page *Page)
{
    AGXW_UNUSED(Context);
    AGXW_UNUSED(VmId);
    if (Page == NULL || Page->cpu_cookie == 0u) {
        return;
    }
    MmFreeContiguousMemorySpecifyCache(
        (PVOID)(ULONG_PTR)Page->cpu_cookie,
        NTASI_AGX_UAT_PAGE_SIZE,
        MmCached);
}

static NTSTATUS AgxwUatHandoffLockRaw(PAGXW_ADAPTER Adapter)
{
    volatile struct ntasi_agx_uat_handoff *handoff;
    ULONGLONG deadline;

    if (!AgxwUatSharedExtentsValid(Adapter)) {
        return STATUS_DEVICE_NOT_READY;
    }
    handoff = Adapter->UatHandoff;

    /* Same two-party Dekker protocol used by current Asahi mem.rs and the
     * existing KMDF path. One second is a terminal firmware-handoff failure,
     * not an unbounded wait. */
    deadline = KeQueryInterruptTime() + 10ull * 1000ull * 1000ull;
    handoff->lock_ap = 1;
    KeMemoryBarrier();
    while (handoff->lock_fw != 0u) {
        if (handoff->turn != 0u) {
            handoff->lock_ap = 0;
            KeMemoryBarrier();
            while (handoff->turn != 0u) {
                if (KeQueryInterruptTime() >= deadline) {
                    return STATUS_IO_TIMEOUT;
                }
                YieldProcessor();
            }
            handoff->lock_ap = 1;
            KeMemoryBarrier();
        }
        if (KeQueryInterruptTime() >= deadline) {
            handoff->lock_ap = 0;
            KeMemoryBarrier();
            return STATUS_IO_TIMEOUT;
        }
        YieldProcessor();
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwUatHandoffLock(PAGXW_ADAPTER Adapter)
{
    if (!AgxwUatSharedExtentsValid(Adapter) ||
        Adapter->UatHandoff->magic_ap != NTASI_AGX_UAT_PPL_MAGIC ||
        Adapter->UatHandoff->magic_fw != NTASI_AGX_UAT_PPL_MAGIC) {
        return STATUS_DEVICE_NOT_READY;
    }
    return AgxwUatHandoffLockRaw(Adapter);
}

static VOID AgxwUatHandoffUnlock(PAGXW_ADAPTER Adapter)
{
    Adapter->UatHandoff->turn = 1;
    KeMemoryBarrier();
    Adapter->UatHandoff->lock_ap = 0;
}

/* PASSIVE_LEVEL + DeviceLock, after verified ASC STOP and before ASC release.
 * The committed active+auto PMGR transaction stays continuously owned; only
 * the stopped firmware epoch is replaced. Validate the complete retained
 * model before the first write, replay its exact sparse image, clear stale
 * firmware magic, and publish magic_ap as the sole AP readiness boundary. */
_Use_decl_annotations_
NTSTATUS AgxwReplayRetainedUatEpochLocked(PAGXW_ADAPTER Adapter)
{
    volatile struct ntasi_agx_uat_handoff *handoff;
    uint64_t physical;
    uint16_t asid;
    uint32_t vm_id;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->PowerDomainsAcquired || !Adapter->GpuPower.active ||
        Adapter->GpuPower.recovery_required ||
        Adapter->AscCpuStarted || Adapter->FirmwareBooted ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0 ||
        !AgxwUatSharedExtentsValid(Adapter) ||
        Adapter->Context0State.started == 0u ||
        Adapter->Context0State.root_allocated == 0u ||
        Adapter->Context0State.published == 0u ||
        Adapter->Context0State.users_configured == 0u ||
        Adapter->Context0State.transition_active != 0u ||
        Adapter->KernelUatMapper.configured == 0u ||
        Adapter->KernelUatMapper.transaction_active != 0u ||
        Adapter->KernelUatMapper.recovery_required != 0u ||
        Adapter->UserUat.kernel_root_configured == 0u ||
        Adapter->UserUat.kernel_ttbr1_physical !=
            Adapter->KernelTtbr1Physical ||
        Adapter->Context0State.ttbr0 == 0u ||
        Adapter->Context0State.ttbr1 == 0u ||
        Adapter->KernelUatMapper.ttbr[NTASI_AGX_UAT_TTBR0] !=
            Adapter->Context0State.ttbr0 ||
        Adapter->KernelUatMapper.ttbr[NTASI_AGX_UAT_TTBR1] !=
            Adapter->Context0State.ttbr1)
        return STATUS_INVALID_DEVICE_STATE;
    if (ntasi_agx_uat_ttbr_decode(
            Adapter->Context0State.ttbr0, &physical, &asid) !=
            NTASI_AGX_UAT_OK ||
        asid != 0u ||
        physical != Adapter->Context0State.root.physical_address ||
        ntasi_agx_uat_ttbr_decode(
            Adapter->Context0State.ttbr1, &physical, &asid) !=
            NTASI_AGX_UAT_OK ||
        asid != 0u || physical != Adapter->KernelTtbr1Physical)
        return STATUS_INVALID_DEVICE_STATE;
    if (agxw_uat_backend_replay_validate(&Adapter->UserUat) !=
        AGXW_UAT_BACKEND_OK)
        return STATUS_INVALID_DEVICE_STATE;

    handoff = Adapter->UatHandoff;
    handoff->magic_ap = 0u;
    KeMemoryBarrier();
    (VOID)InterlockedExchange64(
        (volatile LONG64 *)&Adapter->UatTtbat[0].ttb0,
        (LONG64)Adapter->Context0State.ttbr0);
    (VOID)InterlockedExchange64(
        (volatile LONG64 *)&Adapter->UatTtbat[0].ttb1,
        (LONG64)Adapter->Context0State.ttbr1);
    for (vm_id = 1u; vm_id < NTASI_AGX_UAT_NUM_CONTEXTS; vm_id++) {
        uint64_t ttbr0;
        uint64_t ttbr1;

        if (agxw_uat_backend_replay_slot(
                &Adapter->UserUat, vm_id, &ttbr0, &ttbr1) !=
            AGXW_UAT_BACKEND_OK)
            return STATUS_INVALID_DEVICE_STATE;

        (VOID)InterlockedExchange64(
            (volatile LONG64 *)&Adapter->UatTtbat[vm_id].ttb0,
            (LONG64)ttbr0);
        (VOID)InterlockedExchange64(
            (volatile LONG64 *)&Adapter->UatTtbat[vm_id].ttb1,
            (LONG64)ttbr1);
    }
    handoff->magic_fw = 0u;
    handoff->lock_ap = 0u;
    handoff->lock_fw = 0u;
    handoff->turn = 0u;
    handoff->cur_slot = 0u;
    for (vm_id = 0u; vm_id < ARRAYSIZE(handoff->flush); vm_id++) {
        handoff->flush[vm_id].state = 0u;
        handoff->flush[vm_id].addr = 0u;
        handoff->flush[vm_id].size = 0u;
    }
    KeMemoryBarrier();
    handoff->magic_ap = NTASI_AGX_UAT_PPL_MAGIC;
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

/* PASSIVE_LEVEL and deliberately outside DeviceLock. The firmware-produced
 * magic must be from the newly released ASC epoch because replay cleared it
 * after verified ASC STOP. No stale inherited magic can pass this gate. */
_Use_decl_annotations_
NTSTATUS AgxwWaitForFreshUatFirmwareMagic(PAGXW_ADAPTER Adapter)
{
    ULONGLONG deadline;
    LARGE_INTEGER delay;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->PowerDomainsAcquired || !Adapter->GpuPower.active ||
        !Adapter->AscCpuStarted || !AgxwUatSharedExtentsValid(Adapter) ||
        Adapter->UatHandoff->magic_ap != NTASI_AGX_UAT_PPL_MAGIC)
        return STATUS_INVALID_DEVICE_STATE;

    deadline = KeQueryInterruptTime() + 10ull * 1000ull * 1000ull;
    delay.QuadPart = -10ll * 1000ll; /* relative 1 ms */
    do {
        KeMemoryBarrier();
        if (Adapter->UatHandoff->magic_fw ==
            NTASI_AGX_UAT_PPL_MAGIC)
            return STATUS_SUCCESS;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    } while (KeQueryInterruptTime() < deadline);
    return STATUS_IO_TIMEOUT;
}

static int32_t AgxwUatPublish(void *Context, uint32_t VmId,
                              uint64_t Ttbr0, uint64_t Ttbr1)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    volatile struct ntasi_agx_uat_slot_ttbs *slot;
    uint64_t physical;
    uint16_t asid;
    NTSTATUS status;

    if (adapter == NULL || !adapter->FirmwareBooted ||
        !AgxwUatSharedExtentsValid(adapter) ||
        ntasi_agx_uat_ttbr_decode(Ttbr0, &physical, &asid) !=
            NTASI_AGX_UAT_OK ||
        asid != (uint16_t)VmId ||
        ntasi_agx_uat_ttbr_decode(Ttbr1, &physical, &asid) !=
            NTASI_AGX_UAT_OK ||
        asid != (uint16_t)VmId) {
        return (int32_t)STATUS_DEVICE_NOT_READY;
    }

    status = AgxwUatHandoffLock(adapter);
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }
    if (adapter->UatHandoff->cur_slot == VmId) {
        AgxwUatHandoffUnlock(adapter);
        return (int32_t)STATUS_DEVICE_BUSY;
    }
    slot = &adapter->UatTtbat[VmId];
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb0,
                                (LONG64)Ttbr0);
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb1,
                                (LONG64)Ttbr1);
    AgxwUatHandoffUnlock(adapter);
    return 0;
}

static int32_t AgxwUatUnpublish(void *Context, uint32_t VmId)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    volatile struct ntasi_agx_uat_slot_ttbs *slot;
    NTSTATUS status;

    if (adapter == NULL || VmId == 0u ||
        VmId > AGXW_VM_MAX_USER_CONTEXTS) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    /* 0.1.427: UNPUBLISH MUST NOT DEPEND ON THE FIRMWARE BEING UP.
     *
     * This used to return STATUS_DEVICE_NOT_READY whenever !FirmwareBooted,
     * which turned any recoverable GPU fault into a permanent one: unpublish
     * is the first backend step of AgxwDestroyDevice, so a down firmware made
     * EVERY device teardown fail (measured: device=9/1/8, last=0xC00000A3,
     * process=3/0/3, 23 live UAT contexts of AGXW_MAX_DEVICES=63 and
     * climbing ~1 per DWM restart). dxgkrnl does not retry a failed
     * DestroyDevice, so those devices, their VM slots and their allocations
     * leaked forever -- which is what exhausted the backing pool and made
     * D3D11CreateDevice return E_FAIL, so DWM could not create a graphics
     * device (0x889800b0) and crash-looped ~58 times.
     *
     * A slot only needs a firmware-coordinated handoff while the firmware is
     * actually running and could read it. With the firmware down nothing can
     * observe the TTBAT, so clear it directly and report success; with the
     * shared extents gone there is no slot to clear at all and the unpublish
     * is vacuously complete. Teardown must always be able to make progress. */
    if (!AgxwUatSharedExtentsValid(adapter)) {
        return 0;
    }
    if (!adapter->FirmwareBooted) {
        slot = &adapter->UatTtbat[VmId];
        (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb0, 0);
        (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb1, 0);
        return 0;
    }
    status = AgxwUatHandoffLock(adapter);
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }
    if (adapter->UatHandoff->cur_slot == VmId) {
        AgxwUatHandoffUnlock(adapter);
        return (int32_t)STATUS_DEVICE_BUSY;
    }
    slot = &adapter->UatTtbat[VmId];
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb0, 0);
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb1, 0);
    AgxwUatHandoffUnlock(adapter);
    return 0;
}

static VOID AgxwUatTlbiAsidInstruction(uint32_t VmId)
{
    (VOID)__sys(AGXW_ARM64_TLBI_ASIDE1OS,
                ((uint64_t)(VmId & 0xffu)) << 48);
}

static VOID AgxwUatTlbiAsid(void *Context, uint32_t VmId)
{
    AGXW_UNUSED(Context);
    /* Complete cached PTE stores before invalidation, then complete the TLBI
     * before any later translation-dependent work. The old post-only DSB
     * allowed the invalidation to overtake the descriptor write. */
    __dsb(_ARM64_BARRIER_SY);
    AgxwUatTlbiAsidInstruction(VmId);
    __dsb(_ARM64_BARRIER_SY);
    __isb(_ARM64_BARRIER_SY);
}

static NTSTATUS AgxwUatBackendStatusToNtStatus(
    int Result,
    int32_t PlatformStatus)
{
    switch (Result) {
    case AGXW_UAT_BACKEND_OK:
        return STATUS_SUCCESS;
    case AGXW_UAT_BACKEND_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_UAT_BACKEND_ERR_PLATFORM_UNAVAILABLE:
        return STATUS_NOT_SUPPORTED;
    case AGXW_UAT_BACKEND_ERR_NOT_CONFIGURED:
        return STATUS_DEVICE_NOT_READY;
    case AGXW_UAT_BACKEND_ERR_STATE:
        return STATUS_OBJECT_NAME_COLLISION;
    case AGXW_UAT_BACKEND_ERR_ROOT:
        return STATUS_DATATYPE_MISALIGNMENT;
    case AGXW_UAT_BACKEND_ERR_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case AGXW_UAT_BACKEND_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    case AGXW_UAT_BACKEND_ERR_PLATFORM:
        if (!NT_SUCCESS((NTSTATUS)PlatformStatus)) {
            return (NTSTATUS)PlatformStatus;
        }
        return STATUS_UNSUCCESSFUL;
    default:
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
}

static int32_t AgxwUatVmCreate(
    void *Context,
    uint32_t VmId,
    const struct agxw_vm_description *Description)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    int32_t platform_status;
    int result;

    if (adapter == NULL || Description == NULL ||
        Description->kernel_start != AGXW_VM_KERNEL_START ||
        Description->kernel_end != AGXW_VM_ADDRESS_END) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    result = agxw_uat_backend_context_create(
        &adapter->UserUat, VmId, &platform_status);
    return (int32_t)AgxwUatBackendStatusToNtStatus(result, platform_status);
}

static int32_t AgxwUatVmDestroy(
    void *Context,
    uint32_t VmId,
    const struct agxw_vm_description *Description)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    int32_t platform_status;
    int result;

    if (adapter == NULL || Description == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    result = agxw_uat_backend_context_destroy(
        &adapter->UserUat, VmId, &platform_status);
    return (int32_t)AgxwUatBackendStatusToNtStatus(result, platform_status);
}

_Use_decl_annotations_
VOID AgxwInitializeUserUat(PAGXW_ADAPTER Adapter)
{
    struct agxw_uat_platform_ops ops;

    RtlZeroMemory(&ops, sizeof(ops));
    ops.context = Adapter;
    ops.allocate_root = AgxwUatAllocateRoot;
    ops.free_root = AgxwUatFreeRoot;
    ops.publish = AgxwUatPublish;
    ops.unpublish = AgxwUatUnpublish;
    ops.tlbi_asid = AgxwUatTlbiAsid;
    agxw_uat_backend_init(&Adapter->UserUat, &ops);

    Adapter->VmBackend.context = Adapter;
    Adapter->VmBackend.create_context = AgxwUatVmCreate;
    Adapter->VmBackend.destroy_context = AgxwUatVmDestroy;
    Adapter->Uat = &Adapter->UserUat;
}

_Use_decl_annotations_
NTSTATUS AgxwConfigureUserUatKernelRoot(
    PAGXW_ADAPTER Adapter,
    uint64_t KernelTtbr1Physical)
{
    int result;

    if (Adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    result = agxw_uat_backend_configure_kernel_root(
        &Adapter->UserUat, KernelTtbr1Physical);
    if (result == AGXW_UAT_BACKEND_OK) {
        Adapter->KernelTtbr1Physical = KernelTtbr1Physical;
    }
    return AgxwUatBackendStatusToNtStatus(result, 0);
}

_Use_decl_annotations_
NTSTATUS AgxwUnconfigureUserUatKernelRoot(PAGXW_ADAPTER Adapter)
{
    int result;

    if (Adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    result = agxw_uat_backend_unconfigure_kernel_root(&Adapter->UserUat);
    if (result == AGXW_UAT_BACKEND_OK) {
        Adapter->KernelTtbr1Physical = 0;
    }
    return AgxwUatBackendStatusToNtStatus(result, 0);
}

static int32_t AgxwContext0PrepareHandoff(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    volatile struct ntasi_agx_uat_handoff *handoff;
    ULONGLONG deadline;
    LARGE_INTEGER delay;
    NTSTATUS status;

    if (adapter == NULL || !adapter->AscCpuStarted ||
        !adapter->PowerDomainsAcquired || !AgxwUatSharedExtentsValid(adapter) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return (int32_t)STATUS_DEVICE_NOT_READY;
    }
    handoff = adapter->UatHandoff;
    handoff->magic_ap = NTASI_AGX_UAT_PPL_MAGIC;
    handoff->cur_slot = 0;
    handoff->unk3 = 0;
    KeMemoryBarrier();

    deadline = KeQueryInterruptTime() + 10ull * 1000ull * 1000ull;
    delay.QuadPart = -10ll * 1000ll; /* relative 1 ms, 100 ns units */
    for (;;) {
        status = AgxwUatHandoffLockRaw(adapter);
        if (!NT_SUCCESS(status)) {
            return (int32_t)status;
        }
        if (handoff->magic_fw == NTASI_AGX_UAT_PPL_MAGIC) {
            SIZE_T index;

            for (index = 0; index < ARRAYSIZE(handoff->flush); index++) {
                handoff->flush[index].state = 0;
                handoff->flush[index].addr = 0;
                handoff->flush[index].size = 0;
            }
            KeMemoryBarrier();
            AgxwUatHandoffUnlock(adapter);
            return 0;
        }
        AgxwUatHandoffUnlock(adapter);
        if (KeQueryInterruptTime() >= deadline) {
            return (int32_t)STATUS_IO_TIMEOUT;
        }
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
}

static int32_t AgxwContext0AllocateRoot(
    void *Context, struct agxw_context0_page *OutPage)
{
    struct agxw_uat_page page;
    int32_t status;

    if (OutPage == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&page, sizeof(page));
    status = AgxwUatAllocateRoot(Context, 0u, 1u, &page);
    if (status != 0) {
        return status;
    }
    OutPage->physical_address = page.physical_address;
    OutPage->cpu_cookie = page.cpu_cookie;
    OutPage->platform_cookie = page.platform_cookie;
    return 0;
}

static VOID AgxwContext0FreeRoot(
    void *Context, const struct agxw_context0_page *Page)
{
    struct agxw_uat_page page;

    if (Page == NULL) {
        return;
    }
    page.physical_address = Page->physical_address;
    page.cpu_cookie = Page->cpu_cookie;
    page.platform_cookie = Page->platform_cookie;
    AgxwUatFreeRoot(Context, 0u, &page);
}

static int32_t AgxwContext0Publish(
    void *Context, uint64_t Ttbr0, uint64_t Ttbr1)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    volatile struct ntasi_agx_uat_slot_ttbs *slot;
    uint64_t physical;
    uint16_t asid;
    NTSTATUS status;

    if (adapter == NULL || !adapter->AscCpuStarted ||
        !AgxwUatSharedExtentsValid(adapter) ||
        ntasi_agx_uat_ttbr_decode(Ttbr0, &physical, &asid) !=
            NTASI_AGX_UAT_OK || asid != 0u ||
        ntasi_agx_uat_ttbr_decode(Ttbr1, &physical, &asid) !=
            NTASI_AGX_UAT_OK || asid != 0u) {
        return (int32_t)STATUS_DEVICE_NOT_READY;
    }
    status = AgxwUatHandoffLock(adapter);
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }
    slot = &adapter->UatTtbat[0];
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb0,
                                (LONG64)Ttbr0);
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb1,
                                (LONG64)Ttbr1);
    AgxwUatHandoffUnlock(adapter);
    return 0;
}

static int32_t AgxwContext0Unpublish(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    volatile struct ntasi_agx_uat_slot_ttbs *slot;
    NTSTATUS status;

    if (adapter == NULL || adapter->FirmwareBooted ||
        adapter->UserUat.live_count != 0u ||
        !AgxwUatSharedExtentsValid(adapter)) {
        return (int32_t)STATUS_DEVICE_BUSY;
    }
    /* A partial RTKit boot is independently quiesced by stopping ASC before
     * context-0 teardown. The handoff words remain ordinary reserved DRAM and
     * lock_fw is then stable at zero, matching AppleAgxGpu's proven shutdown
     * order. Do not require a running peer merely to clear its dead slot. */
    status = AgxwUatHandoffLock(adapter);
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }
    slot = &adapter->UatTtbat[0];
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb0, 0);
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb1, 0);
    AgxwUatHandoffUnlock(adapter);
    return 0;
}

/* agxw_kernel_policy emits global leaves (nG=0) in the shared TTBR1.
 * ASIDE1OS for ASID zero can leave those translations live across page
 * reuse. Finish the broadcast before returning pages to the allocator. */
VOID AgxwUatInvalidateGlobalMappings(VOID)
{
    __dsb(_ARM64_BARRIER_SY);
    (VOID)__sys(AGXW_ARM64_TLBI_VMALLE1OS, 0);
    __dsb(_ARM64_BARRIER_SY);
    __isb(_ARM64_BARRIER_SY);
}

static VOID AgxwContext0Tlbi(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter != NULL &&
        adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION)
        AgxwUatInvalidateGlobalMappings();
    else
        AgxwUatTlbiAsid(Context, 0u);
}

static int32_t AgxwContext0ConfigureUsers(
    void *Context, uint64_t KernelTtbr1Physical)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    struct agxw_kernel_uat_page root0;
    struct agxw_kernel_uat_page root1;
    NTSTATUS status;
    int result;

    if (adapter == NULL ||
        adapter->Context0State.root.cpu_cookie == 0u ||
        adapter->ApertureBases[NTASI_AGX_RESOURCE_PAGETABLES] == NULL ||
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_PAGETABLES] <
            NTASI_AGX_UAT_PAGE_SIZE) {
        return (int32_t)STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(&root0, sizeof(root0));
    RtlZeroMemory(&root1, sizeof(root1));
    root0.physical_address =
        adapter->Context0State.root.physical_address;
    root0.cpu_cookie = adapter->Context0State.root.cpu_cookie;
    root0.platform_cookie = adapter->Context0State.root.platform_cookie;
    root1.physical_address = KernelTtbr1Physical;
    root1.cpu_cookie = (uint64_t)(ULONG_PTR)
        adapter->ApertureBases[NTASI_AGX_RESOURCE_PAGETABLES];

    /*
     * TTBR1's root is NOT allocated here -- it is the page-table region m1n1
     * hands off, and it SURVIVES a driver restart still holding the previous
     * instance's kernel entries, whose next-level tables this mapper does not
     * own.  The first kernel mapping of a restart therefore walks into a table
     * it cannot claim and the core refuses it: measured on a PnP restart as
     * AGXW_KERNEL_UAT_ERR_CORE surfacing as STATUS_DATA_ERROR out of the first
     * initdata build, every firmware sub-step flag still clear.
     *
     * DO NOT "fix" this by zeroing the root.  That was tried on 2026-08-17 and
     * it is not a clearing operation -- it is a live translation change under a
     * GPU and firmware that are still running against those tables, and the
     * machine answered with CRITICAL_STRUCTURE_CORRUPTION (0x109, P4 0x108) on
     * the very next restart.  The mappings have to be taken down by the
     * instance that made them, on the stop path, not wiped by the next one.
     */
    result = agxw_kernel_uat_configure(
        &adapter->KernelUatMapper, &root0, &root1,
        0u, UINT64_C(0xffffffffffffc000));
    if (result != AGXW_KERNEL_UAT_OK) {
        return result == AGXW_KERNEL_UAT_ERR_PLATFORM_UNAVAILABLE
                   ? (int32_t)STATUS_NOT_SUPPORTED
                   : (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    status = AgxwConfigureUserUatKernelRoot(
        adapter, KernelTtbr1Physical);
    if (!NT_SUCCESS(status)) {
        (VOID)agxw_kernel_uat_unconfigure(&adapter->KernelUatMapper);
        return (int32_t)status;
    }
    return 0;
}

static int32_t AgxwContext0UnconfigureUsers(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    NTSTATUS status;
    int result;

    status = AgxwUnconfigureUserUatKernelRoot(adapter);
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }
    result = agxw_kernel_uat_unconfigure(&adapter->KernelUatMapper);
    if (result == AGXW_KERNEL_UAT_OK) {
        return 0;
    }
    if (result == AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED) {
        return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
    }
    return (int32_t)STATUS_DEVICE_BUSY;
}

static int32_t AgxwKernelUatAllocatePage(
    void *Context, uint32_t Level, struct agxw_kernel_uat_page *OutPage)
{
    struct agxw_uat_page page;
    int32_t status;

    if (OutPage == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&page, sizeof(page));
    status = AgxwUatAllocateRoot(Context, 0u, Level, &page);
    if (status != 0) {
        return status;
    }
    OutPage->physical_address = page.physical_address;
    OutPage->cpu_cookie = page.cpu_cookie;
    OutPage->platform_cookie = page.platform_cookie;
    return 0;
}

static VOID AgxwKernelUatFreePage(
    void *Context, const struct agxw_kernel_uat_page *Page)
{
    struct agxw_uat_page page;

    if (Page == NULL) {
        return;
    }
    page.physical_address = Page->physical_address;
    page.cpu_cookie = Page->cpu_cookie;
    page.platform_cookie = Page->platform_cookie;
    AgxwUatFreeRoot(Context, 0u, &page);
}

static int32_t AgxwKernelUatRead64(
    void *Context, const struct agxw_kernel_uat_page *Page,
    uint32_t Offset, uint64_t *OutValue)
{
    AGXW_UNUSED(Context);
    if (Page == NULL || Page->cpu_cookie == 0u || OutValue == NULL ||
        (Offset & 7u) != 0u ||
        Offset > NTASI_AGX_UAT_PAGE_SIZE - sizeof(uint64_t)) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    *OutValue = *(volatile uint64_t *)(
        (PUCHAR)(ULONG_PTR)Page->cpu_cookie + Offset);
    return 0;
}

static int32_t AgxwKernelUatWrite64(
    void *Context, const struct agxw_kernel_uat_page *Page,
    uint32_t Offset, uint64_t Value)
{
    AGXW_UNUSED(Context);
    if (Page == NULL || Page->cpu_cookie == 0u || (Offset & 7u) != 0u ||
        Offset > NTASI_AGX_UAT_PAGE_SIZE - sizeof(uint64_t)) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    *(volatile uint64_t *)(
        (PUCHAR)(ULONG_PTR)Page->cpu_cookie + Offset) = Value;
    return 0;
}

_Use_decl_annotations_
VOID AgxwInitializeContext0(PAGXW_ADAPTER Adapter)
{
    RtlZeroMemory(&Adapter->Context0Ops, sizeof(Adapter->Context0Ops));
    Adapter->Context0Ops.context = Adapter;
    Adapter->Context0Ops.prepare_handoff = AgxwContext0PrepareHandoff;
    Adapter->Context0Ops.allocate_root = AgxwContext0AllocateRoot;
    Adapter->Context0Ops.free_root = AgxwContext0FreeRoot;
    Adapter->Context0Ops.publish = AgxwContext0Publish;
    Adapter->Context0Ops.unpublish = AgxwContext0Unpublish;
    Adapter->Context0Ops.tlbi = AgxwContext0Tlbi;
    Adapter->Context0Ops.configure_users = AgxwContext0ConfigureUsers;
    Adapter->Context0Ops.unconfigure_users = AgxwContext0UnconfigureUsers;
    agxw_context0_state_init(&Adapter->Context0State);

    RtlZeroMemory(&Adapter->KernelUatOps,
                  sizeof(Adapter->KernelUatOps));
    Adapter->KernelUatOps.context = Adapter;
    Adapter->KernelUatOps.allocate_page = AgxwKernelUatAllocatePage;
    Adapter->KernelUatOps.free_page = AgxwKernelUatFreePage;
    Adapter->KernelUatOps.read64 = AgxwKernelUatRead64;
    Adapter->KernelUatOps.write64 = AgxwKernelUatWrite64;
    Adapter->KernelUatOps.sync_tlbi = AgxwContext0Tlbi;
    agxw_kernel_uat_init(&Adapter->KernelUatMapper,
                         &Adapter->KernelUatOps);
}

static int32_t AgxwUserUatAllocatePage(
    void *Context, uint32_t Level, struct agxw_kernel_uat_page *OutPage)
{
    PAGXW_USER_UAT_STATE state = (PAGXW_USER_UAT_STATE)Context;
    struct agxw_uat_page page;
    int32_t status;

    if (state == NULL || state->Adapter == NULL || OutPage == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&page, sizeof(page));
    status = AgxwUatAllocateRoot(
        state->Adapter, 0u, Level, &page);
    if (status != 0) {
        return status;
    }
    OutPage->physical_address = page.physical_address;
    OutPage->cpu_cookie = page.cpu_cookie;
    OutPage->platform_cookie = page.platform_cookie;
    return 0;
}

static VOID AgxwUserUatFreePage(
    void *Context, const struct agxw_kernel_uat_page *Page)
{
    PAGXW_USER_UAT_STATE state = (PAGXW_USER_UAT_STATE)Context;
    struct agxw_uat_page page;

    if (state == NULL || state->Adapter == NULL || Page == NULL) {
        return;
    }
    page.physical_address = Page->physical_address;
    page.cpu_cookie = Page->cpu_cookie;
    page.platform_cookie = Page->platform_cookie;
    AgxwUatFreeRoot(state->Adapter, 0u, &page);
}

static int32_t AgxwUserUatRead64(
    void *Context, const struct agxw_kernel_uat_page *Page,
    uint32_t Offset, uint64_t *OutValue)
{
    AGXW_UNUSED(Context);
    return AgxwKernelUatRead64(NULL, Page, Offset, OutValue);
}

static int32_t AgxwUserUatWrite64(
    void *Context, const struct agxw_kernel_uat_page *Page,
    uint32_t Offset, uint64_t Value)
{
    AGXW_UNUSED(Context);
    return AgxwKernelUatWrite64(NULL, Page, Offset, Value);
}

static VOID AgxwUserUatSync(void *Context)
{
    PAGXW_USER_UAT_STATE state = (PAGXW_USER_UAT_STATE)Context;
    uint64_t asid_mask = 0u;
    uint32_t vm_id;

    if (state == NULL || state->Adapter == NULL || !state->Configured ||
        state->RootPhysicalAddress == 0u)
        return;

    /* A WDDM GPU-VA root belongs to the process. Every D3DKMT device in
     * that process has a distinct firmware ASID but adopts the same TTBR0.
     * A KMD heap mutation is therefore visible through every such ASID;
     * invalidating only the device that first materialized the heap leaves
     * sibling Vulkan devices free to reuse a stale walk-cache entry. */
    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        struct agxw_uat_context context;

        if (agxw_uat_backend_context_lookup(
                &state->Adapter->UserUat, vm_id, &context) ==
                AGXW_UAT_BACKEND_OK &&
            context.root.physical_address == state->RootPhysicalAddress)
            asid_mask |= UINT64_C(1) << vm_id;
    }
    if (asid_mask == 0u)
        return;

    /* One process-root mutation may feed many ASIDs. Batch the architectural
     * ordering sequence instead of paying a full DSB/ISB pair per alias. */
    __dsb(_ARM64_BARRIER_SY);
    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        if ((asid_mask & (UINT64_C(1) << vm_id)) != 0u)
            AgxwUatTlbiAsidInstruction(vm_id);
    }
    __dsb(_ARM64_BARRIER_SY);
    __isb(_ARM64_BARRIER_SY);
}

static int32_t AgxwUserUatResolvePage(
    void *Context, uint64_t PhysicalAddress,
    struct agxw_kernel_uat_page *OutPage)
{
    PAGXW_USER_UAT_STATE state = (PAGXW_USER_UAT_STATE)Context;
    uint64_t cpu_cookie;

    if (state == NULL || state->Adapter == NULL || OutPage == NULL ||
        !AgxwResolveGpuCpuPageLocked(
            state->Adapter, PhysicalAddress, &cpu_cookie)) {
        return (int32_t)STATUS_NOT_FOUND;
    }
    RtlZeroMemory(OutPage, sizeof(*OutPage));
    OutPage->physical_address = PhysicalAddress;
    OutPage->cpu_cookie = cpu_cookie;
    return 0;
}

static PAGXW_USER_UAT_STATE AgxwAllocateUserUatState(
    _In_ PAGXW_ADAPTER Adapter)
{
    PAGXW_USER_UAT_STATE state;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return NULL;
    state = (PAGXW_USER_UAT_STATE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*state), AGXW_USER_UAT_STATE_TAG);
    if (state == NULL)
        return NULL;
    RtlZeroMemory(state, sizeof(*state));
    state->Adapter = Adapter;
    state->ReferenceCount = 1u;
    state->PageTableMutationGeneration = 1u;
    state->Ops.context = state;
    state->Ops.allocate_page = AgxwUserUatAllocatePage;
    state->Ops.free_page = AgxwUserUatFreePage;
    state->Ops.read64 = AgxwUserUatRead64;
    state->Ops.write64 = AgxwUserUatWrite64;
    state->Ops.sync_tlbi = AgxwUserUatSync;
    state->Ops.resolve_page = AgxwUserUatResolvePage;
    agxw_kernel_uat_init(&state->Mapper, &state->Ops);
    return state;
}

_Use_decl_annotations_
NTSTATUS AgxwInitializeUserUatDevice(PAGXW_DEVICE Device)
{
    PAGXW_USER_UAT_STATE state;

    if (Device == NULL || Device->Adapter == NULL || Device->SystemDevice ||
        Device->UserUatState != NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    state = AgxwAllocateUserUatState(Device->Adapter);
    if (state == NULL)
        return STATUS_NO_MEMORY;
    Device->UserUatState = state;
    return STATUS_SUCCESS;
}

/* DeviceLock is held. A single portable mapper must own every KMD-created
 * table and DVA mapping below one process-owned TTBR0. Keeping a mapper per
 * D3DKMT device lets the second logical device reserve the same fixed kernel
 * heap DVA and collide with the first device's leaf in their shared root. */
static PAGXW_USER_UAT_STATE AgxwFindProcessUserUatStateLocked(
    _In_ PAGXW_ADAPTER Adapter, _In_ PAGXW_DEVICE Device,
    uint64_t RootPhysicalAddress)
{
    uint32_t vm_id;

    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        PAGXW_DEVICE candidate = Adapter->UserDevices[vm_id];
        PAGXW_USER_UAT_STATE state;

        if (candidate == NULL || candidate == Device ||
            candidate->Magic != AGXW_DEVICE_MAGIC ||
            candidate->Adapter != Adapter || candidate->SystemDevice ||
            candidate->KmdProcess != Device->KmdProcess ||
            candidate->Pasid != Device->Pasid ||
            candidate->UserUatState == NULL)
            continue;
        state = candidate->UserUatState;
        if (state->Adapter == Adapter && state->Configured &&
            state->KmdProcess == Device->KmdProcess &&
            state->Pasid == Device->Pasid &&
            state->RootPhysicalAddress == RootPhysicalAddress &&
            state->ReferenceCount != 0u &&
            state->ReferenceCount != MAXULONG)
            return state;
    }
    return NULL;
}

static VOID AgxwFreeUserUatState(_Inout_ PAGXW_USER_UAT_STATE State)
{
    if (State == NULL)
        return;
    AgxwUserUatInvalidateReadRetentionLocked(State);
    AgxwUserUatInvalidateWcCertificateLocked(State);
    AgxwUserUatInvalidateReadRangeCertificateLocked(State);
    if (State->WcPageCertificateTable.entries != NULL) {
        RtlZeroMemory(
            State->WcPageCertificateTable.entries,
            State->WcPageCertificateBytes);
        ExFreePoolWithTag(
            State->WcPageCertificateTable.entries,
            AGXW_USER_UAT_WC_CERTIFICATE_TAG);
        State->WcPageCertificateTable.entries = NULL;
        State->WcPageCertificateBytes = 0u;
    }
    if (State->ReadRangeCertificateTable.entries != NULL) {
        RtlZeroMemory(
            State->ReadRangeCertificateTable.entries,
            State->ReadRangeCertificateBytes);
        ExFreePoolWithTag(
            State->ReadRangeCertificateTable.entries,
            AGXW_USER_UAT_READ_RANGE_CERTIFICATE_TAG);
        State->ReadRangeCertificateTable.entries = NULL;
        State->ReadRangeCertificateBytes = 0u;
    }
    RtlZeroMemory(State, sizeof(*State));
    ExFreePoolWithTag(State, AGXW_USER_UAT_STATE_TAG);
}

/* Withdraw a root generation only after the process queue heap has removed
 * its mirror from that mapper. If mapper teardown finds an unrelated owner,
 * restore the queue mirror before reporting the retryable failure. */
static NTSTATUS AgxwUnconfigureUserUatStateLocked(
    _Inout_ PAGXW_USER_UAT_STATE State)
{
    NTSTATUS status;
    NTSTATUS rollback;
    int result;

    if (State == NULL || State->Adapter == NULL || !State->Configured ||
        State->KmdProcess == NULL || State->ReferenceCount != 1u)
        return STATUS_INVALID_DEVICE_STATE;
    status = AgxwQueueUnmapProcessRootGenerationLocked(
        State->Adapter, State->KmdProcess, State->Pasid, State);
    if (!NT_SUCCESS(status))
        return status;
    result = agxw_kernel_uat_unconfigure(&State->Mapper);
    if (result != AGXW_KERNEL_UAT_OK) {
        rollback = AgxwQueueMapProcessRootGenerationLocked(
            State->Adapter, State->KmdProcess, State->Pasid, State);
        if (!NT_SUCCESS(rollback)) {
            (VOID)InterlockedExchange(&State->Adapter->PagingPoisoned, 1);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        return AgxwUserUatStatus(State, result);
    }
    State->Configured = FALSE;
    State->RootPhysicalAddress = 0u;
    State->KmdProcess = NULL;
    State->Pasid = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwConfigureFreshUserUatStateLocked(
    _Inout_ PAGXW_USER_UAT_STATE State, _In_ PAGXW_DEVICE Device,
    _In_ const struct agxw_uat_context *Context, uint64_t RootCpu)
{
    struct agxw_kernel_uat_page root0;
    struct agxw_kernel_uat_page root1;
    NTSTATUS status;
    int result;

    if (State == NULL || Device == NULL || Context == NULL ||
        State->Adapter != Device->Adapter || State->ReferenceCount != 1u ||
        State->Configured || State->Mapper.configured != 0u ||
        State->Mapper.table_count != 0u ||
        State->Mapper.mapping_count != 0u ||
        State->Mapper.transaction_active != 0u ||
        State->Mapper.recovery_required != 0u ||
        Context->root.physical_address == 0u || RootCpu == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    RtlZeroMemory(&root0, sizeof(root0));
    RtlZeroMemory(&root1, sizeof(root1));
    root0.physical_address = Context->root.physical_address;
    root0.cpu_cookie = RootCpu;
    root1.physical_address = Device->Adapter->KernelTtbr1Physical;
    root1.cpu_cookie = (uint64_t)(ULONG_PTR)
        Device->Adapter->ApertureBases[NTASI_AGX_RESOURCE_PAGETABLES];
    result = agxw_kernel_uat_configure(
        &State->Mapper, &root0, &root1,
        AGXW_VM_KERNEL_START, AGXW_VM_ADDRESS_END);
    if (result != AGXW_KERNEL_UAT_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    State->RootPhysicalAddress = Context->root.physical_address;
    State->KmdProcess = Device->KmdProcess;
    State->Pasid = Device->Pasid;
    State->Configured = TRUE;

    status = AgxwQueueMapProcessRootGenerationLocked(
        Device->Adapter, Device->KmdProcess, Device->Pasid, State);
    if (NT_SUCCESS(status)) {
        State->QueueReconciledGeneration =
            State->PageTableMutationGeneration;
        return STATUS_SUCCESS;
    }

    /* The queue helper rolls back every successful block mirror before it
     * returns failure, so this fresh mapper is empty and reusable. */
    result = agxw_kernel_uat_unconfigure(&State->Mapper);
    if (result != AGXW_KERNEL_UAT_OK) {
        (VOID)InterlockedExchange(&Device->Adapter->PagingPoisoned, 1);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    agxw_kernel_uat_init(&State->Mapper, &State->Ops);
    State->RootPhysicalAddress = 0u;
    State->KmdProcess = NULL;
    State->Pasid = 0u;
    State->Configured = FALSE;
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwConfigureUserUatVmLocked(
    PAGXW_ADAPTER Adapter, uint32_t VmId)
{
    PAGXW_DEVICE device;
    PAGXW_USER_UAT_STATE state;
    PAGXW_USER_UAT_STATE shared_state;
    PAGXW_USER_UAT_STATE target_state = NULL;
    struct agxw_uat_context context;
    uint64_t root_cpu;
    BOOLEAN target_owned = FALSE;
    NTSTATUS status;

    if (Adapter == NULL || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT) {
        return STATUS_INVALID_PARAMETER;
    }
    device = Adapter->UserDevices[VmId];
    if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
        device->Adapter != Adapter || device->VmId != VmId ||
        device->UserUatState == NULL ||
        agxw_uat_backend_context_lookup(
            &Adapter->UserUat, VmId, &context) != AGXW_UAT_BACKEND_OK ||
        context.root_owned != 0u ||
        !AgxwResolveGpuCpuPageLocked(
            Adapter, context.root.physical_address, &root_cpu) ||
        Adapter->KernelTtbr1Physical == 0u ||
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_PAGETABLES] == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    state = device->UserUatState;
    if (state->Configured &&
        state->RootPhysicalAddress == context.root.physical_address) {
        return state->Adapter == Adapter &&
                       state->KmdProcess == device->KmdProcess &&
                       state->Pasid == device->Pasid &&
                       state->ReferenceCount != 0u
                   ? STATUS_SUCCESS
                   : STATUS_INVALID_DEVICE_STATE;
    }
    shared_state = AgxwFindProcessUserUatStateLocked(
        Adapter, device, context.root.physical_address);
    if (!state->Configured && shared_state != NULL &&
        shared_state != state) {
        /* A not-yet-published device owns only its fresh empty mapper. The
         * configured process mapper remains the sole owner of all borrowed
         * and KMD-created tables below the shared root. */
        if (state->Configured || state->ReferenceCount != 1u ||
            state->Mapper.configured != 0u ||
            state->Mapper.table_count != 0u ||
            state->Mapper.mapping_count != 0u ||
            state->Mapper.transaction_active != 0u ||
            state->Mapper.recovery_required != 0u)
            return STATUS_INVALID_DEVICE_STATE;
        shared_state->ReferenceCount++;
        device->UserUatState = shared_state;
        AgxwFreeUserUatState(state);
        return STATUS_SUCCESS;
    }
    if (!state->Configured)
        return AgxwConfigureFreshUserUatStateLocked(
            state, device, &context, root_cpu);

    /* Root replacement is a generation migration, not an in-place mapper
     * reset. Other ASIDs may legally remain on the old root until their own
     * SetRoot callback, while both generations must resolve the one process
     * heap at identical DVAs. */
    if (shared_state != NULL) {
        if (shared_state == state ||
            shared_state->ReferenceCount == MAXULONG)
            return STATUS_INVALID_DEVICE_STATE;
        shared_state->ReferenceCount++;
        target_state = shared_state;
    } else {
        target_state = AgxwAllocateUserUatState(Adapter);
        if (target_state == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        target_owned = TRUE;
        status = AgxwConfigureFreshUserUatStateLocked(
            target_state, device, &context, root_cpu);
        if (!NT_SUCCESS(status)) {
            /* A rollback failure deliberately leaves the mapper configured
             * and paging poisoned so its still-owned tables remain reachable.
             * Only an empty, successfully reset state may be freed here. */
            if (!target_state->Configured)
                AgxwFreeUserUatState(target_state);
            return status;
        }
    }

    if (state->ReferenceCount > 1u) {
        state->ReferenceCount--;
    } else {
        status = AgxwUnconfigureUserUatStateLocked(state);
        if (!NT_SUCCESS(status)) {
            if (target_owned) {
                NTSTATUS cleanup =
                    AgxwUnconfigureUserUatStateLocked(target_state);

                if (NT_SUCCESS(cleanup))
                    AgxwFreeUserUatState(target_state);
                else
                    status = STATUS_DEVICE_HARDWARE_ERROR;
            } else {
                target_state->ReferenceCount--;
            }
            return status;
        }
        AgxwFreeUserUatState(state);
    }
    device->UserUatState = target_state;
    return STATUS_SUCCESS;
}

/* DeviceLock must be held. The user mapper retains both imported VidMm
 * tables and KMD-owned intermediate tables with their exact CPU cookies, so
 * a submit walk never needs to remap arbitrary physical memory. */
_Use_decl_annotations_
BOOLEAN AgxwResolveUserUatCpuSpanLocked(
    PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t PhysicalAddress,
    SIZE_T Length, uint64_t *CpuCookie)
{
    PAGXW_DEVICE device;
    PAGXW_USER_UAT_STATE state;

    if (CpuCookie != NULL) {
        *CpuCookie = 0u;
    }
    if (Adapter == NULL || CpuCookie == NULL || Length == 0u || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT) {
        return FALSE;
    }
    device = Adapter->UserDevices[VmId];
    if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
        device->Adapter != Adapter || device->VmId != VmId ||
        device->UserUatState == NULL) {
        return FALSE;
    }
    state = device->UserUatState;
    if (!state->Configured) {
        return FALSE;
    }
    return agxw_kernel_uat_resolve_cpu_span_cached(
               &state->Mapper, &state->TableLookup, PhysicalAddress, Length,
               CpuCookie) ==
           AGXW_KERNEL_UAT_OK;
}

_Use_decl_annotations_
NTSTATUS AgxwEnsureUserUatConfiguredLocked(PAGXW_DEVICE Device)
{
    PAGXW_ADAPTER adapter;
    PAGXW_USER_UAT_STATE state;
    struct agxw_uat_context context;
    uint64_t process_root;
    UINT root_entries;
    int32_t platform_status = STATUS_SUCCESS;
    int result;

    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->Adapter == NULL || Device->SystemDevice ||
        Device->VmId == 0u || Device->UserUatState == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    adapter = Device->Adapter;
    state = Device->UserUatState;
    if (!AgxwProcessRootSnapshotLocked(
            adapter, Device->KmdProcess, Device->Pasid,
            &process_root, &root_entries))
        return STATUS_INVALID_HANDLE;
    if (process_root == 0u ||
        root_entries != agxw_page_table_entry_count(2u))
        return STATUS_DEVICE_NOT_READY;
    if (agxw_uat_backend_context_lookup(
            &adapter->UserUat, Device->VmId, &context) !=
        AGXW_UAT_BACKEND_OK)
        return STATUS_INVALID_DEVICE_STATE;
    if (AgxwUserUatStateMatchesProcessLocked(
            state, adapter, Device->KmdProcess, Device->Pasid) &&
        state->RootPhysicalAddress == process_root &&
        context.root.physical_address == process_root &&
        context.root_owned == 0u)
        return STATUS_SUCCESS;
    if (context.root.physical_address != process_root ||
        context.root_owned != 0u) {
        result = agxw_uat_backend_context_set_root(
            &adapter->UserUat, Device->VmId, process_root,
            &platform_status);
        if (result != AGXW_UAT_BACKEND_OK) {
            if (!NT_SUCCESS((NTSTATUS)platform_status))
                return (NTSTATUS)platform_status;
            return STATUS_INVALID_DEVICE_STATE;
        }
    }
    return AgxwConfigureUserUatVmLocked(adapter, Device->VmId);
}

static NTSTATUS AgxwUserUatStatus(
    PAGXW_USER_UAT_STATE State, int Result)
{
    if (Result == AGXW_KERNEL_UAT_OK) {
        return STATUS_SUCCESS;
    }
    if (State != NULL &&
        (Result == AGXW_KERNEL_UAT_ERR_PLATFORM ||
         Result == AGXW_KERNEL_UAT_ERR_ROLLBACK) &&
        !NT_SUCCESS((NTSTATUS)State->Mapper.platform_status)) {
        return (NTSTATUS)State->Mapper.platform_status;
    }
    switch (Result) {
    case AGXW_KERNEL_UAT_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_KERNEL_UAT_ERR_NOT_CONFIGURED:
        return STATUS_DEVICE_NOT_READY;
    case AGXW_KERNEL_UAT_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case AGXW_KERNEL_UAT_ERR_CONFLICT:
        return STATUS_CONFLICTING_ADDRESSES;
    case AGXW_KERNEL_UAT_ERR_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case AGXW_KERNEL_UAT_ERR_ROLLBACK:
    case AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED:
        return STATUS_DEVICE_HARDWARE_ERROR;
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

_Use_decl_annotations_
BOOLEAN AgxwUserUatStateIsConfiguredLocked(PAGXW_USER_UAT_STATE State)
{
    return State != NULL && State->Adapter != NULL && State->Configured &&
           State->RootPhysicalAddress != 0u && State->KmdProcess != NULL &&
           State->ReferenceCount != 0u && State->Mapper.configured != 0u;
}

_Use_decl_annotations_
BOOLEAN AgxwUserUatStateMatchesProcessLocked(
    PAGXW_USER_UAT_STATE State, PAGXW_ADAPTER Adapter,
    HANDLE KmdProcess, ULONG Pasid)
{
    return AgxwUserUatStateIsConfiguredLocked(State) &&
           State->Adapter == Adapter && State->KmdProcess == KmdProcess &&
           State->Pasid == Pasid;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatSubmitEpochLocked(
    PAGXW_DEVICE Device, uintptr_t *VmIdentity,
    uint64_t *MappingGeneration)
{
    PAGXW_USER_UAT_STATE state;

    if (VmIdentity != NULL)
        *VmIdentity = 0u;
    if (MappingGeneration != NULL)
        *MappingGeneration = 0u;
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        VmIdentity == NULL || MappingGeneration == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Device->UserUatState;
    if (!AgxwUserUatStateMatchesProcessLocked(
            state, Device->Adapter, Device->KmdProcess, Device->Pasid))
        return STATUS_DEVICE_NOT_READY;
    if (state->PageTableMutationGeneration == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    *VmIdentity = (uintptr_t)state;
    *MappingGeneration = state->PageTableMutationGeneration;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
BOOLEAN AgxwUserUatSubmitEpochCurrentLocked(
    PAGXW_DEVICE Device, uintptr_t VmIdentity,
    uint64_t MappingGeneration)
{
    uintptr_t current_identity = 0u;
    uint64_t current_generation = 0u;

    return VmIdentity != 0u && MappingGeneration != 0u &&
           NT_SUCCESS(AgxwUserUatSubmitEpochLocked(
               Device, &current_identity, &current_generation)) &&
           current_identity == VmIdentity &&
           current_generation == MappingGeneration;
}

static NTSTATUS AgxwUserUatWcCertificateKeyLocked(
    PAGXW_DEVICE Device,
    struct agxw_wc_binding_certificate_key *Key)
{
    PAGXW_USER_UAT_STATE state;
    PAGXW_PROCESS process;
    NTSTATUS status;

    if (Key != NULL)
        RtlZeroMemory(Key, sizeof(*Key));
    if (Device == NULL || Key == NULL || Device->Adapter == NULL ||
        Device->KmdProcess == NULL || Device->UserUatState == NULL)
        return STATUS_INVALID_PARAMETER;
    state = Device->UserUatState;
    status = AgxwUserUatSubmitEpochLocked(
        Device, &Key->vm_identity, &Key->mapping_generation);
    if (!NT_SUCCESS(status))
        return status;
    process = (PAGXW_PROCESS)Device->KmdProcess;
    if (process->Magic != AGXW_PROCESS_MAGIC ||
        process->Adapter != Device->Adapter ||
        state->KmdProcess != process ||
        process->DirectBindingGeneration == 0u)
        return STATUS_INVALID_HANDLE;
    Key->process_cookie = (uintptr_t)process;
    Key->process_generation = process->DirectBindingGeneration;
    Key->vm_id = Device->VmId;
    Key->binding_mutation_generation =
        AgxwDirectBindingMutationGenerationLocked(
            Device->Adapter, process);
    Key->pfn_conflict_generation =
        AgxwDirectBindingPfnConflictGenerationLocked(Device->Adapter);
    return Key->binding_mutation_generation != 0u &&
                   Key->pfn_conflict_generation != 0u
               ? STATUS_SUCCESS
               : STATUS_NOT_FOUND;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatWcCertificatePrepareLocked(
    PAGXW_DEVICE Device,
    enum agxw_wc_binding_certificate_match *MatchReason)
{
    PAGXW_USER_UAT_STATE state;
    struct agxw_wc_binding_certificate_key requested_key;
    struct agxw_wc_page_certificate_entry *entries;
    SIZE_T bytes;
    NTSTATUS status;
    int match = AGXW_WC_CERTIFICATE_COLD;

    if (MatchReason != NULL)
        *MatchReason = AGXW_WC_CERTIFICATE_INVALID;
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        MatchReason == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Device->UserUatState;
    status = AgxwUserUatWcCertificateKeyLocked(Device, &requested_key);
    if (!NT_SUCCESS(status)) {
        *MatchReason = status == STATUS_NOT_FOUND
                           ? AGXW_WC_CERTIFICATE_BINDING_CHANGED
                           : AGXW_WC_CERTIFICATE_UAT_CHANGED;
        AgxwUserUatInvalidateWcCertificateLocked(state);
        return status;
    }
    if (state->WcPageCertificateKeyValid) {
        match = agxw_wc_binding_certificate_key_match(
            &state->WcPageCertificateKey, &requested_key,
            MatchReason);
        if (match != AGXW_WC_CERTIFICATE_MATCH)
            AgxwUserUatInvalidateWcCertificateLocked(state);
    }
    if (state->WcPageCertificateTable.entries == NULL) {
        bytes = (SIZE_T)AGXW_USER_UAT_WC_PAGE_CERTIFICATE_CAPACITY *
                sizeof(*entries);
        entries = (struct agxw_wc_page_certificate_entry *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, bytes,
            AGXW_USER_UAT_WC_CERTIFICATE_TAG);
        if (entries == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        if (agxw_wc_page_certificate_table_init(
                &state->WcPageCertificateTable, entries,
                AGXW_USER_UAT_WC_PAGE_CERTIFICATE_CAPACITY) !=
            AGXW_DIRECT_BINDING_OK) {
            ExFreePoolWithTag(entries, AGXW_USER_UAT_WC_CERTIFICATE_TAG);
            return STATUS_INVALID_DEVICE_STATE;
        }
        state->WcPageCertificateBytes = bytes;
    }
    state->WcPageCertificateKey = requested_key;
    state->WcPageCertificateKeyValid = TRUE;
    *MatchReason = (enum agxw_wc_binding_certificate_match)match;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwUserUatWcCertificateRangeBounds(
    const struct agxw_submit_read_range *Range,
    uint64_t *First, uint64_t *End, uint64_t *PageCount)
{
    const uint64_t page_mask = AGXW_DIRECT_BINDING_PAGE_SIZE - 1u;
    uint64_t byte_end;
    uint64_t first;
    uint64_t end;

    if (First != NULL)
        *First = 0u;
    if (End != NULL)
        *End = 0u;
    if (PageCount != NULL)
        *PageCount = 0u;
    if (Range == NULL || First == NULL || End == NULL ||
        PageCount == NULL || Range->length == 0u ||
        Range->gpu_va > UINT64_MAX - Range->length)
        return STATUS_INVALID_PARAMETER;
    byte_end = Range->gpu_va + Range->length;
    first = Range->gpu_va & ~page_mask;
    if (byte_end > UINT64_MAX - page_mask)
        return STATUS_INTEGER_OVERFLOW;
    end = (byte_end + page_mask) & ~page_mask;
    if (first == 0u || end <= first ||
        (end - first) / AGXW_DIRECT_BINDING_PAGE_SIZE > UINT32_MAX)
        return STATUS_INVALID_PARAMETER;
    *First = first;
    *End = end;
    *PageCount = (end - first) / AGXW_DIRECT_BINDING_PAGE_SIZE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatWcCertificateReplayRangeLocked(
    PAGXW_DEVICE Device,
    const struct agxw_submit_read_range *Range,
    PAGXW_DIRECT_FLUSH_RUN FlushRun,
    uint64_t *PageCount)
{
    PAGXW_USER_UAT_STATE state;
    uint64_t first;
    uint64_t end;
    uint64_t pages;
    uint64_t va;
    NTSTATUS status;

    if (PageCount != NULL)
        *PageCount = 0u;
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        FlushRun == NULL || PageCount == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Device->UserUatState;
    if (!state->WcPageCertificateKeyValid ||
        state->WcPageCertificateTable.entries == NULL)
        return STATUS_NOT_FOUND;
    status = AgxwUserUatWcCertificateRangeBounds(
        Range, &first, &end, &pages);
    if (!NT_SUCCESS(status))
        return status;

    /* Prove the complete range before mutating the submit-wide census. A
     * partial hit falls back to the exact UAT/direct-binding walk with no
     * replayed prefix left behind. */
    for (va = first; va < end; va += AGXW_DIRECT_BINDING_PAGE_SIZE) {
        uint64_t physical;
        int result = agxw_wc_page_certificate_lookup(
            &state->WcPageCertificateTable, va, &physical);

        if (result == AGXW_DIRECT_BINDING_NOT_FOUND)
            return STATUS_NOT_FOUND;
        if (result != AGXW_DIRECT_BINDING_OK) {
            AgxwUserUatInvalidateWcCertificateLocked(state);
            return STATUS_DATA_ERROR;
        }
    }
    for (va = first; va < end; va += AGXW_DIRECT_BINDING_PAGE_SIZE) {
        uint64_t physical;
        int result = agxw_wc_page_certificate_lookup(
            &state->WcPageCertificateTable, va, &physical);

        if (result != AGXW_DIRECT_BINDING_OK) {
            AgxwUserUatInvalidateWcCertificateLocked(state);
            return STATUS_DATA_ERROR;
        }
        status = AgxwDirectFlushRunAddWriteCombined(
            Device->Adapter, FlushRun, physical);
        if (!NT_SUCCESS(status))
            return status;
    }
    *PageCount = pages;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatWcCertificatePublishPageLocked(
    PAGXW_DEVICE Device, uint64_t GpuVa, uint64_t PhysicalAddress,
    BOOLEAN *Inserted)
{
    PAGXW_USER_UAT_STATE state;
    int inserted = 0;
    int result;

    if (Inserted != NULL)
        *Inserted = FALSE;
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        Inserted == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Device->UserUatState;
    if (!state->WcPageCertificateKeyValid ||
        state->WcPageCertificateTable.entries == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    result = agxw_wc_page_certificate_publish(
        &state->WcPageCertificateTable, GpuVa, PhysicalAddress,
        &inserted);
    if (result == AGXW_DIRECT_BINDING_STALE) {
        AgxwUserUatInvalidateWcCertificateLocked(state);
        return STATUS_DATA_ERROR;
    }
    if (result != AGXW_DIRECT_BINDING_OK)
        return STATUS_INVALID_DEVICE_STATE;
    *Inserted = inserted != 0;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatReadRangeCertificatePrepareLocked(
    PAGXW_DEVICE Device,
    uint64_t TtbatPhysical,
    enum agxw_read_range_certificate_match *MatchReason)
{
    PAGXW_USER_UAT_STATE state;
    struct agxw_read_range_certificate_key requested_key;
    struct agxw_read_range_certificate_entry *entries;
    SIZE_T bytes;
    NTSTATUS status;
    int match = AGXW_READ_RANGE_CERTIFICATE_COLD;

    if (MatchReason != NULL)
        *MatchReason = AGXW_READ_RANGE_CERTIFICATE_INVALID;
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        Device->Adapter == NULL || MatchReason == NULL ||
        TtbatPhysical == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Device->UserUatState;
    RtlZeroMemory(&requested_key, sizeof(requested_key));
    status = AgxwUserUatWcCertificateKeyLocked(
        Device, &requested_key.binding);
    if (!NT_SUCCESS(status)) {
        *MatchReason = status == STATUS_NOT_FOUND
                           ? AGXW_READ_RANGE_CERTIFICATE_BINDING_CHANGED
                           : AGXW_READ_RANGE_CERTIFICATE_UAT_CHANGED;
        AgxwUserUatInvalidateReadRangeCertificateLocked(state);
        return status;
    }
    if (!AgxwUserUatStateIsConfiguredLocked(state) ||
        state->RootPhysicalAddress == 0u) {
        *MatchReason = AGXW_READ_RANGE_CERTIFICATE_UAT_CHANGED;
        AgxwUserUatInvalidateReadRangeCertificateLocked(state);
        return STATUS_DEVICE_NOT_READY;
    }
    requested_key.ttbat_physical = TtbatPhysical;
    requested_key.root_physical_address = state->RootPhysicalAddress;
    /* DeviceLock is held for the whole read-set sync; the shadow map only
     * mutates under it, so this snapshot is stable for the submit. */
    requested_key.shadow_lookup_generation =
        Device->Adapter->AllocationShadowLookupGeneration;
    if (state->ReadRangeCertificateKeyValid) {
        match = agxw_read_range_certificate_key_match(
            &state->ReadRangeCertificateKey, &requested_key,
            MatchReason);
        if (match != AGXW_READ_RANGE_CERTIFICATE_MATCH)
            AgxwUserUatInvalidateReadRangeCertificateLocked(state);
    }
    if (state->ReadRangeCertificateTable.entries == NULL) {
        bytes = (SIZE_T)AGXW_USER_UAT_READ_RANGE_CERTIFICATE_CAPACITY *
                sizeof(*entries);
        entries =
            (struct agxw_read_range_certificate_entry *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, bytes,
                AGXW_USER_UAT_READ_RANGE_CERTIFICATE_TAG);
        if (entries == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        if (agxw_read_range_certificate_table_init(
                &state->ReadRangeCertificateTable, entries,
                AGXW_USER_UAT_READ_RANGE_CERTIFICATE_CAPACITY) !=
            AGXW_DIRECT_BINDING_OK) {
            ExFreePoolWithTag(
                entries, AGXW_USER_UAT_READ_RANGE_CERTIFICATE_TAG);
            return STATUS_INVALID_DEVICE_STATE;
        }
        state->ReadRangeCertificateBytes = bytes;
    }
    state->ReadRangeCertificateKey = requested_key;
    state->ReadRangeCertificateKeyValid = TRUE;
    *MatchReason = (enum agxw_read_range_certificate_match)match;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwUserUatReadRangeCertificateLookupRangeLocked(
    PAGXW_DEVICE Device, const struct agxw_submit_read_range *Range,
    uint64_t *PageCount)
{
    PAGXW_USER_UAT_STATE state;
    uint64_t first;
    uint64_t end;
    uint64_t bound_pages;
    uint64_t certified_pages = 0u;
    NTSTATUS status;
    int result;

    if (PageCount != NULL)
        *PageCount = 0u;
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        Device->Adapter == NULL || Range == NULL ||
        PageCount == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Device->UserUatState;
    if (!state->ReadRangeCertificateKeyValid ||
        state->ReadRangeCertificateTable.entries == NULL)
        return STATUS_NOT_FOUND;
    /* Same bounds arithmetic the exact census uses; a range it would refuse
     * is a range this certificate must refuse. */
    status = AgxwUserUatWcCertificateRangeBounds(
        Range, &first, &end, &bound_pages);
    if (!NT_SUCCESS(status))
        return STATUS_NOT_FOUND;
    result = agxw_read_range_certificate_lookup(
        &state->ReadRangeCertificateTable, Range->gpu_va, Range->length,
        &certified_pages);
    if (result == AGXW_DIRECT_BINDING_NOT_FOUND)
        return STATUS_NOT_FOUND;
    if (result != AGXW_DIRECT_BINDING_OK ||
        certified_pages != bound_pages) {
        /* An entry disagreeing with its own derivable page cover is not a
         * miss; it is corruption, and the table can no longer be trusted. */
        AgxwUserUatInvalidateReadRangeCertificateLocked(state);
        return STATUS_DATA_ERROR;
    }
    *PageCount = certified_pages;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatReadRangeCertificateReplayRangeLocked(
    PAGXW_DEVICE Device,
    const struct agxw_submit_read_range *Range,
    PAGXW_DIRECT_FLUSH_RUN FlushRun,
    uint64_t *PageCount)
{
    uint64_t certified_pages = 0u;
    NTSTATUS status;

    if (FlushRun == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwUserUatReadRangeCertificateLookupRangeLocked(
        Device, Range, &certified_pages);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwDirectFlushRunNoteReplayedWriteCombined(
        Device->Adapter, FlushRun, certified_pages);
    if (!NT_SUCCESS(status))
        return status;
    *PageCount = certified_pages;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatReadRangeCertificateReplayPrefixLocked(
    PAGXW_DEVICE Device,
    uint64_t GpuVa,
    uint64_t MaxLength,
    PAGXW_DIRECT_FLUSH_RUN FlushRun,
    uint64_t *CoveredLength,
    uint64_t *PageCount)
{
    PAGXW_USER_UAT_STATE state;
    uint64_t covered = 0u;
    uint64_t certified_pages = 0u;
    int result;
    NTSTATUS status;

    if (CoveredLength != NULL)
        *CoveredLength = 0u;
    if (PageCount != NULL)
        *PageCount = 0u;
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        Device->Adapter == NULL || FlushRun == NULL ||
        CoveredLength == NULL || PageCount == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = (PAGXW_USER_UAT_STATE)Device->UserUatState;
    if (!AgxwUserUatStateIsConfiguredLocked(state) ||
        !state->ReadRangeCertificateKeyValid ||
        state->ReadRangeCertificateTable.entries == NULL)
        return STATUS_NOT_FOUND;
    result = agxw_read_range_certificate_lookup_prefix(
        &state->ReadRangeCertificateTable, GpuVa, MaxLength,
        &covered, &certified_pages);
    if (result == AGXW_DIRECT_BINDING_STALE) {
        AgxwUserUatInvalidateReadRangeCertificateLocked(state);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (result != AGXW_DIRECT_BINDING_OK)
        return STATUS_NOT_FOUND;
    status = AgxwDirectFlushRunNoteReplayedWriteCombined(
        Device->Adapter, FlushRun, certified_pages);
    if (!NT_SUCCESS(status))
        return status;
    *CoveredLength = covered;
    *PageCount = certified_pages;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatReadRangeCertificateProveDirectRangeLocked(
    PAGXW_DEVICE Device,
    const struct agxw_submit_read_range *Range,
    uint64_t *PageCount)
{
    return AgxwUserUatReadRangeCertificateLookupRangeLocked(
        Device, Range, PageCount);
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatReadRangeCertificatePublishRangeLocked(
    PAGXW_DEVICE Device,
    const struct agxw_submit_read_range *Range,
    uint64_t PageCount, BOOLEAN *Inserted)
{
    PAGXW_USER_UAT_STATE state;
    uint64_t first;
    uint64_t end;
    uint64_t bound_pages;
    NTSTATUS status;
    int inserted = 0;
    int result;

    if (Inserted != NULL)
        *Inserted = FALSE;
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        Range == NULL || Inserted == NULL || PageCount == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Device->UserUatState;
    if (!state->ReadRangeCertificateKeyValid ||
        state->ReadRangeCertificateTable.entries == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    /* Only a range the replay path can later re-derive is worth keeping,
     * and the census page count must equal that derivation exactly. */
    status = AgxwUserUatWcCertificateRangeBounds(
        Range, &first, &end, &bound_pages);
    if (!NT_SUCCESS(status) || bound_pages != PageCount)
        return STATUS_NOT_SUPPORTED;
    result = agxw_read_range_certificate_publish(
        &state->ReadRangeCertificateTable, Range->gpu_va, Range->length,
        PageCount, &inserted);
    if (result == AGXW_DIRECT_BINDING_STALE) {
        AgxwUserUatInvalidateReadRangeCertificateLocked(state);
        return STATUS_DATA_ERROR;
    }
    if (result != AGXW_DIRECT_BINDING_OK)
        return STATUS_INVALID_DEVICE_STATE;
    *Inserted = inserted != 0;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
uint32_t AgxwUserUatReadRangeCertificateOccupancyLocked(
    PAGXW_DEVICE Device)
{
    PAGXW_USER_UAT_STATE state;

    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return 0u;
    state = Device->UserUatState;
    return state->ReadRangeCertificateKeyValid
               ? state->ReadRangeCertificateTable.live
               : 0u;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatReadRetentionLookupLocked(
    PAGXW_DEVICE Device,
    const struct agxw_submit_read_range *Ranges,
    uint32_t RangeCount,
    uintptr_t *VmIdentity,
    uint64_t *MappingGeneration,
    PAGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    PAGXW_USER_UAT_STATE state;

    if (VmIdentity != NULL)
        *VmIdentity = 0u;
    if (MappingGeneration != NULL)
        *MappingGeneration = 0u;
    if (Snapshot != NULL)
        *Snapshot = NULL;
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        VmIdentity == NULL || MappingGeneration == NULL ||
        Snapshot == NULL || RangeCount > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        (RangeCount != 0u && Ranges == NULL) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Device->UserUatState;
    {
        NTSTATUS status = AgxwUserUatSubmitEpochLocked(
            Device, VmIdentity, MappingGeneration);

        if (!NT_SUCCESS(status))
            return status;
    }
    if (state->ReadRetentionCache == NULL)
        return STATUS_NOT_FOUND;
    if (!AgxwReadRetentionSnapshotMatchesLocked(
            state->ReadRetentionCache, (uintptr_t)state,
            state->PageTableMutationGeneration,
            state->Adapter->AllocationShadowLookupGeneration,
            Ranges, RangeCount))
        return STATUS_NOT_FOUND;
    AgxwReadRetentionSnapshotReferenceLocked(
        state->ReadRetentionCache);
    *Snapshot = state->ReadRetentionCache;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatReadRetentionPublishLocked(
    PAGXW_DEVICE Device,
    PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    const struct agxw_submit_read_range *Ranges,
    uint32_t RangeCount)
{
    PAGXW_USER_UAT_STATE state;
    PAGXW_READ_RETENTION_SNAPSHOT old;

    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        Snapshot == NULL || RangeCount > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        (RangeCount != 0u && Ranges == NULL) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    state = Device->UserUatState;
    if (!AgxwUserUatStateMatchesProcessLocked(
            state, Device->Adapter, Device->KmdProcess, Device->Pasid) ||
        !AgxwReadRetentionSnapshotMatchesLocked(
            Snapshot, (uintptr_t)state,
            state->PageTableMutationGeneration,
            state->Adapter->AllocationShadowLookupGeneration,
            Ranges, RangeCount))
        return STATUS_RETRY;
    AgxwReadRetentionSnapshotReferenceLocked(Snapshot);
    old = state->ReadRetentionCache;
    state->ReadRetentionCache = Snapshot;
    if (old != NULL)
        AgxwReadRetentionSnapshotReleaseLocked(Device->Adapter, old);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
BOOLEAN AgxwUserUatReadRetentionSnapshotCurrentLocked(
    PAGXW_DEVICE Device,
    const AGXW_READ_RETENTION_SNAPSHOT *Snapshot)
{
    PAGXW_USER_UAT_STATE state;

    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL ||
        Snapshot == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    state = Device->UserUatState;
    return AgxwUserUatStateMatchesProcessLocked(
               state, Device->Adapter, Device->KmdProcess, Device->Pasid) &&
           AgxwReadRetentionSnapshotEpochMatchesLocked(
               Snapshot, (uintptr_t)state,
               state->PageTableMutationGeneration,
               state->Adapter->AllocationShadowLookupGeneration);
}

_Use_decl_annotations_
VOID AgxwInvalidateUserUatReadRetentionAllocationLocked(
    PAGXW_ADAPTER Adapter, PAGXW_ALLOCATION Allocation)
{
    uint32_t vm_id;

    if (Adapter == NULL || Allocation == NULL)
        return;
    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        PAGXW_DEVICE device = Adapter->UserDevices[vm_id];
        PAGXW_USER_UAT_STATE state;
        uint32_t previous;

        if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
            device->Adapter != Adapter || device->SystemDevice ||
            device->UserUatState == NULL)
            continue;
        state = device->UserUatState;
        for (previous = 1u; previous < vm_id; previous++) {
            PAGXW_DEVICE prior = Adapter->UserDevices[previous];

            if (prior != NULL && prior->Magic == AGXW_DEVICE_MAGIC &&
                prior->Adapter == Adapter &&
                prior->UserUatState == state)
                break;
        }
        if (previous < vm_id || state->ReadRetentionCache == NULL ||
            !AgxwReadRetentionSnapshotContainsAllocationLocked(
                state->ReadRetentionCache, Allocation))
            continue;
        AgxwUserUatInvalidateReadRetentionLocked(state);
    }
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatStateMapPagesLocked(
    PAGXW_USER_UAT_STATE State, uint64_t DeviceAddress,
    const uint64_t *PhysicalPages, SIZE_T PageCount,
    const struct ntasi_agx_uat_prot *Protection)
{
    struct ntasi_agx_uat_path_snapshot *journal;
    SIZE_T index;
    int result;
    NTSTATUS status;

    if (!AgxwUserUatStateIsConfiguredLocked(State) ||
        PhysicalPages == NULL || Protection == NULL || PageCount == 0u ||
        PageCount > UINT32_MAX ||
        PageCount > MAXSIZE_T / sizeof(*journal) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < PageCount; index++) {
        if (PhysicalPages[index] == 0u ||
            (PhysicalPages[index] &
             (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
            (PhysicalPages[index] >> 48) != 0u) {
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }
    journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
        POOL_FLAG_PAGED, PageCount * sizeof(*journal),
        AGXW_USER_UAT_JOURNAL_TAG);
    if (journal == NULL) {
        return STATUS_NO_MEMORY;
    }
    result = agxw_kernel_uat_map_pages(
        &State->Mapper, DeviceAddress, PhysicalPages,
        (uint32_t)PageCount, Protection, journal, PageCount);
    ExFreePoolWithTag(journal, AGXW_USER_UAT_JOURNAL_TAG);
    status = AgxwUserUatStatus(State, result);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwDirectBindingApplyKmdMapLocked(
        State->Adapter, State->KmdProcess, DeviceAddress,
        PhysicalPages, PageCount, AGXW_DIRECT_CACHE_WRITEBACK,
        (uintptr_t)State,
        AgxwUserUatBindingOwnerGenerationLocked(State));
    if (!NT_SUCCESS(status)) {
        /* MapPages is transactional to its callers. If cache provenance
         * cannot be published, remove the new UAT leaves before reporting
         * failure so a queue never inherits a live, unauthenticated alias. */
        journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
            POOL_FLAG_PAGED, PageCount * sizeof(*journal),
            AGXW_USER_UAT_JOURNAL_TAG);
        if (journal == NULL ||
            agxw_kernel_uat_unmap_pages(
                &State->Mapper, DeviceAddress, (uint32_t)PageCount,
                journal, PageCount) != AGXW_KERNEL_UAT_OK) {
            (VOID)InterlockedExchange(&State->Adapter->PagingPoisoned, 1);
        }
        if (journal != NULL)
            ExFreePoolWithTag(journal, AGXW_USER_UAT_JOURNAL_TAG);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatStateReconcilePagesLocked(
    PAGXW_USER_UAT_STATE State, uint64_t DeviceAddress,
    const uint64_t *PhysicalPages, SIZE_T PageCount,
    const struct ntasi_agx_uat_prot *Protection)
{
    struct ntasi_agx_uat_path_snapshot *journal;
    int result;
    NTSTATUS status;

    if (!AgxwUserUatStateIsConfiguredLocked(State) ||
        PhysicalPages == NULL || Protection == NULL || PageCount == 0u ||
        PageCount > UINT32_MAX ||
        PageCount > MAXSIZE_T / sizeof(*journal) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
        POOL_FLAG_PAGED, PageCount * sizeof(*journal),
        AGXW_USER_UAT_JOURNAL_TAG);
    if (journal == NULL)
        return STATUS_NO_MEMORY;
    result = agxw_kernel_uat_reconcile_pages(
        &State->Mapper, DeviceAddress, PhysicalPages,
        (uint32_t)PageCount, Protection, journal, PageCount);
    ExFreePoolWithTag(journal, AGXW_USER_UAT_JOURNAL_TAG);
    status = AgxwUserUatStatus(State, result);
    if (!NT_SUCCESS(status))
        return status;
    return AgxwDirectBindingApplyKmdMapLocked(
        State->Adapter, State->KmdProcess, DeviceAddress,
        PhysicalPages, PageCount, AGXW_DIRECT_CACHE_WRITEBACK,
        (uintptr_t)State,
        AgxwUserUatBindingOwnerGenerationLocked(State));
}

_Use_decl_annotations_
BOOLEAN AgxwUserUatStateNeedsQueueReconcileLocked(
    PAGXW_USER_UAT_STATE State)
{
    return AgxwUserUatStateIsConfiguredLocked(State) &&
           State->QueueReconciledGeneration !=
               State->PageTableMutationGeneration;
}

_Use_decl_annotations_
VOID AgxwUserUatStateMarkQueueReconciledLocked(
    PAGXW_USER_UAT_STATE State)
{
    if (AgxwUserUatStateIsConfiguredLocked(State))
        State->QueueReconciledGeneration =
            State->PageTableMutationGeneration;
}

_Use_decl_annotations_
VOID AgxwNoteUserUatProcessPageTableMutationLocked(
    PAGXW_ADAPTER Adapter, HANDLE KmdProcess,
    uint64_t MutationVa, uint64_t MutationLength)
{
    uint32_t vm_id;

    if (Adapter == NULL)
        return;
    AgxwBumpUatMutationGenerationLocked(Adapter);
    if (KmdProcess == NULL)
        return;
    for (vm_id = 1u; vm_id < AGXW_VM_CONTEXT_COUNT; vm_id++) {
        PAGXW_DEVICE device = Adapter->UserDevices[vm_id];
        PAGXW_USER_UAT_STATE state;
        uint32_t previous;

        if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
            device->Adapter != Adapter || device->SystemDevice ||
            device->KmdProcess != KmdProcess ||
            device->UserUatState == NULL)
            continue;
        state = device->UserUatState;
        if (!AgxwUserUatStateIsConfiguredLocked(state))
            continue;
        for (previous = 1u; previous < vm_id; previous++) {
            PAGXW_DEVICE prior = Adapter->UserDevices[previous];

            if (prior != NULL && prior->Magic == AGXW_DEVICE_MAGIC &&
                prior->Adapter == Adapter &&
                prior->UserUatState == state)
                break;
        }
        if (previous < vm_id)
            continue;
        {
            uint64_t old_generation =
                state->PageTableMutationGeneration;
            uint64_t new_generation;
            BOOLEAN retention_advanced = FALSE;

            if (old_generation != UINT64_MAX) {
                new_generation = old_generation + 1u;
                if (state->ReadRetentionCache != NULL) {
                    retention_advanced =
                        AgxwReadRetentionSnapshotAdvanceDisjointMappingLocked(
                            state->ReadRetentionCache,
                            (uintptr_t)state,
                            old_generation, new_generation,
                            MutationVa, MutationLength,
                            AgxwDirectBindingMutationGenerationLocked(
                                state->Adapter, state->KmdProcess),
                            AgxwDirectBindingPfnConflictGenerationLocked(
                                state->Adapter),
                            state->Adapter->
                                AllocationShadowLookupGeneration);
                }
            } else {
                /* Never roll a retained proof across epoch wrap. */
                new_generation = 1u;
            }
            if (!retention_advanced)
                AgxwUserUatInvalidateReadRetentionLocked(state);
            state->PageTableMutationGeneration = new_generation;
        }
        AgxwUserUatInvalidateWcCertificateLocked(state);
        AgxwUserUatInvalidateReadRangeCertificateLocked(state);
    }
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatStateUnmapPagesLocked(
    PAGXW_USER_UAT_STATE State, uint64_t DeviceAddress, SIZE_T PageCount)
{
    struct ntasi_agx_uat_path_snapshot *journal;
    int result;
    NTSTATUS status;

    if (!AgxwUserUatStateIsConfiguredLocked(State) ||
        PageCount == 0u || PageCount > UINT32_MAX ||
        PageCount > MAXSIZE_T / sizeof(*journal) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
        POOL_FLAG_PAGED, PageCount * sizeof(*journal),
        AGXW_USER_UAT_JOURNAL_TAG);
    if (journal == NULL) {
        return STATUS_NO_MEMORY;
    }
    result = agxw_kernel_uat_unmap_pages(
        &State->Mapper, DeviceAddress, (uint32_t)PageCount,
        journal, PageCount);
    ExFreePoolWithTag(journal, AGXW_USER_UAT_JOURNAL_TAG);
    status = AgxwUserUatStatus(State, result);
    if (NT_SUCCESS(status)) {
        AgxwDirectBindingRemoveRangeLocked(
            State->Adapter, State->KmdProcess,
            DeviceAddress, PageCount);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatMapPagesLocked(
    PAGXW_DEVICE Device, uint64_t DeviceAddress,
    const uint64_t *PhysicalPages, SIZE_T PageCount,
    const struct ntasi_agx_uat_prot *Protection)
{
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxwUserUatStateMapPagesLocked(
        Device->UserUatState, DeviceAddress, PhysicalPages,
        PageCount, Protection);
}

_Use_decl_annotations_
NTSTATUS AgxwUserUatUnmapPagesLocked(
    PAGXW_DEVICE Device, uint64_t DeviceAddress, SIZE_T PageCount)
{
    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->SystemDevice || Device->UserUatState == NULL)
        return STATUS_INVALID_PARAMETER;
    return AgxwUserUatStateUnmapPagesLocked(
        Device->UserUatState, DeviceAddress, PageCount);
}

_Use_decl_annotations_
BOOLEAN AgxwUserUatDeviceCanDestroyLocked(PAGXW_DEVICE Device)
{
    PAGXW_USER_UAT_STATE state;

    if (Device == NULL || Device->UserUatState == NULL) {
        return Device != NULL;
    }
    state = Device->UserUatState;
    if (state->ReferenceCount > 1u)
        return TRUE;
    return state->Mapper.transaction_active == 0u &&
           state->Mapper.recovery_required == 0u;
}

_Use_decl_annotations_
NTSTATUS AgxwDestroyUserUatDeviceLocked(PAGXW_DEVICE Device)
{
    PAGXW_USER_UAT_STATE state;
    NTSTATUS status;

    if (Device == NULL || Device->UserUatState == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return Device != NULL && Device->UserUatState == NULL
                   ? STATUS_SUCCESS
                   : STATUS_INVALID_PARAMETER;
    }
    state = Device->UserUatState;
    if (state->Adapter != Device->Adapter ||
        state->ReferenceCount == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    if (state->ReferenceCount > 1u) {
        state->ReferenceCount--;
        Device->UserUatState = NULL;
        return STATUS_SUCCESS;
    }
    if (state->Configured) {
        status = AgxwUnconfigureUserUatStateLocked(state);
        if (!NT_SUCCESS(status))
            return status;
    }
    Device->UserUatState = NULL;
    AgxwFreeUserUatState(state);
    return STATUS_SUCCESS;
}

static int32_t AgxwContext0FailureStatus(PAGXW_ADAPTER Adapter, int Result)
{
    NTSTATUS status = (NTSTATUS)Adapter->Context0State.platform_status;

    if (Result == AGXW_CONTEXT0_ERR_ROLLBACK ||
        (Adapter->Context0State.published != 0u &&
         Adapter->Context0State.root_allocated != 0u)) {
        return AGXW_HW_BACKEND_ACQUIRE_RETAINED;
    }
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }
    switch (Result) {
    case AGXW_CONTEXT0_ERR_ARGUMENT:
        return (int32_t)STATUS_INVALID_PARAMETER;
    case AGXW_CONTEXT0_ERR_PLATFORM_UNAVAILABLE:
        return (int32_t)STATUS_NOT_SUPPORTED;
    case AGXW_CONTEXT0_ERR_STATE:
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    case AGXW_CONTEXT0_ERR_ROOT:
        return (int32_t)STATUS_DATATYPE_MISALIGNMENT;
    default:
        return (int32_t)STATUS_DRIVER_INTERNAL_ERROR;
    }
}

_Use_decl_annotations_
int32_t AgxwAcquireKernelUat(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    int result;

    if (adapter == NULL || !adapter->AscCpuStarted ||
        adapter->KernelTtbr1Physical == 0u) {
        return (int32_t)STATUS_DEVICE_NOT_READY;
    }
    result = agxw_context0_start(
        &adapter->Context0State, &adapter->Context0Ops,
        adapter->KernelTtbr1Physical);
    return result == AGXW_CONTEXT0_OK
               ? 0
               : AgxwContext0FailureStatus(adapter, result);
}

_Use_decl_annotations_
int32_t AgxwReleaseKernelUat(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    int result;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    if (adapter->RtkitInitialized) {
        return (int32_t)STATUS_DEVICE_BUSY;
    }
    result = agxw_context0_stop(
        &adapter->Context0State, &adapter->Context0Ops);
    if (result == AGXW_CONTEXT0_OK) {
        return 0;
    }
    if (!NT_SUCCESS((NTSTATUS)adapter->Context0State.platform_status)) {
        return adapter->Context0State.platform_status;
    }
    return (int32_t)STATUS_INVALID_DEVICE_STATE;
}

static NTSTATUS AgxwKernelUatStatus(PAGXW_ADAPTER Adapter, int Result)
{
    if (Result == AGXW_KERNEL_UAT_OK) {
        return STATUS_SUCCESS;
    }
    if (Adapter != NULL &&
        (Result == AGXW_KERNEL_UAT_ERR_PLATFORM ||
         Result == AGXW_KERNEL_UAT_ERR_ROLLBACK) &&
        !NT_SUCCESS((NTSTATUS)Adapter->KernelUatMapper.platform_status)) {
        return (NTSTATUS)Adapter->KernelUatMapper.platform_status;
    }
    /* Four distinct codes fall through to STATUS_DATA_ERROR below, and a
     * restart that fails in the firmware handoff reports only that status --
     * which of them it was is the whole diagnosis. */
    if (Result != AGXW_KERNEL_UAT_OK)
        (VOID)InterlockedExchange(&AgxwLastUatResult, (LONG)Result);
    switch (Result) {
    case AGXW_KERNEL_UAT_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_KERNEL_UAT_ERR_NOT_CONFIGURED:
        return STATUS_DEVICE_NOT_READY;
    case AGXW_KERNEL_UAT_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case AGXW_KERNEL_UAT_ERR_CONFLICT:
        return STATUS_CONFLICTING_ADDRESSES;
    case AGXW_KERNEL_UAT_ERR_NOT_FOUND:
        return STATUS_NOT_FOUND;
    case AGXW_KERNEL_UAT_ERR_ROLLBACK:
    case AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED:
        return STATUS_DEVICE_HARDWARE_ERROR;
    default:
        return STATUS_DATA_ERROR;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwKernelUatMapPages(
    PAGXW_ADAPTER Adapter, uint64_t DeviceAddress,
    const uint64_t *PhysicalPages, SIZE_T PageCount,
    AGXW_KERNEL_PROTECTION Protection)
{
    const struct ntasi_agx_uat_prot *protection;
    struct ntasi_agx_uat_path_snapshot *journal;
    uint64_t length;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || PhysicalPages == NULL || PageCount == 0u ||
        PageCount > UINT32_MAX ||
        PageCount > MAXSIZE_T / sizeof(*journal)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (PageCount > UINT64_MAX / NTASI_AGX_UAT_PAGE_SIZE) {
        return STATUS_INTEGER_OVERFLOW;
    }
    length = (uint64_t)PageCount * NTASI_AGX_UAT_PAGE_SIZE;
    protection = agxw_kernel_policy_protection(Protection);
    if (protection == NULL ||
        !agxw_kernel_policy_validate(DeviceAddress, length, Protection)) {
        return STATUS_INVALID_ADDRESS;
    }
    journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
        POOL_FLAG_PAGED, PageCount * sizeof(*journal),
        AGXW_KERNEL_UAT_JOURNAL_TAG);
    if (journal == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    result = agxw_kernel_uat_map_pages(
        &Adapter->KernelUatMapper, DeviceAddress, PhysicalPages,
        (uint32_t)PageCount, protection, journal, PageCount);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    status = AgxwKernelUatStatus(Adapter, result);
    ExFreePoolWithTag(journal, AGXW_KERNEL_UAT_JOURNAL_TAG);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwKernelUatUnmapPages(
    PAGXW_ADAPTER Adapter, uint64_t DeviceAddress, SIZE_T PageCount)
{
    struct ntasi_agx_uat_path_snapshot *journal;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || PageCount == 0u || PageCount > UINT32_MAX ||
        PageCount > MAXSIZE_T / sizeof(*journal)) {
        return STATUS_INVALID_PARAMETER;
    }
    journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
        POOL_FLAG_PAGED, PageCount * sizeof(*journal),
        AGXW_KERNEL_UAT_JOURNAL_TAG);
    if (journal == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    result = agxw_kernel_uat_unmap_pages(
        &Adapter->KernelUatMapper, DeviceAddress, (uint32_t)PageCount,
        journal, PageCount);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    status = AgxwKernelUatStatus(Adapter, result);
    ExFreePoolWithTag(journal, AGXW_KERNEL_UAT_JOURNAL_TAG);
    return status;
}
