/* SPDX-License-Identifier: MIT */

/*
 * INITGUID must precede the first inclusion of any header that pulls in
 * guiddef.h, so that wdmguid.h's DEFINE_GUID entries emit actual storage
 * rather than extern declarations. Without it GUID_DEVICE_INTERFACE_ARRIVAL
 * links as an unresolved external.
 *
 * wdmguid.h lives in the SDK include set
 * (windows-sdk-cpp-26100.6584/.../shared/wdmguid.h), not the WDK one; both are
 * already on this build's include path. GUID_DEVICE_INTERFACE_ARRIVAL is
 * {cb3a4004-46f0-11d0-b08f-00609713053f} there, corroborated independently by
 * mingw-w64's ddk/wdmguid.h.
 */
#define INITGUID
#include <ntddk.h>
#include <wdmguid.h>

#include "AppleBcmDartClient.h"

#include <string.h>

#define DARTC_LOG(_prefix, _level, _format, ...)                              \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_level), "%s(dart): " _format, (_prefix), \
               __VA_ARGS__)

static const GUID AppleBcmDartClientInterfaceGuid =
    NTASI_DART_CLIENT_INTERFACE_GUID_INITIALIZER;

#define APPLE_BCM_DART_REG_DMA_CACHED  L"DmaCached"
#define APPLE_BCM_DART_REG_DART_BYPASS L"DartBypass"

/*
 * Direct dart-apcie0 support for DartBypass=1 mode.
 *
 * T8103 (dart,t8020): apcie rejects >32-bit inbound DMA addresses
 * (PORT_INT_REQADDR_GT32), Aura maps 0x681008000 and puts PCI 01:00.0 on
 * SID 0. T6000 (dart,t6000, J316s): the same register layout lives at
 * 0x581008000 (ADT /arm-io/dart-apcie0 and DRT0), Aura programs port 0
 * RID2SID so both functions use SID 1, and the leaf PTE moves the physical
 * offset from bits [39:14] to bits [39:10] while keeping 16-KiB pages.
 *
 * Either way the driver installs its own L1/L2, maps 32-bit IOVA
 * 0x00100000.. to the contiguous DMA arena, and maps the identity MSI
 * doorbell page (IOVA 0xffffc000 -> PA 0xffffc000) into the same L1 so
 * device MSI writes never fault.
 */
#define APPLE_DART_APCIE0_SIZE               APPLE_BCM_DART_APCIE0_SIZE
#define APPLE_BCM_DART_IOVA_BASE             0x00100000ULL
#define APPLE_BCM_DART_IOVA_LIMIT            (1ULL << 32)
#define APPLE_BCM_DART_L2_START_INDEX       (APPLE_BCM_DART_IOVA_BASE >> 14)
#define APPLE_BCM_DART_L2_ENTRIES            2048u
#define APPLE_T8103_DART_PA_LIMIT            (1ULL << 36)
#define APPLE_T6000_DART_PA_LIMIT            (1ULL << 42)
#define APPLE_BCM_DART_MSI_PAGE_BASE                                        \
    (NTASI_APPLE_BCM_MSI_DOORBELL_IOVA & ~(NTASI_DART_CLIENT_PAGE_SIZE - 1u))
#define APPLE_BCM_DART_MSI_L1_INDEX          127u
#define APPLE_BCM_DART_MSI_L2_INDEX          2047u

#define DART_T8020_STREAM_COMMAND            0x20u
#define DART_T8020_STREAM_COMMAND_BUSY       (1u << 2)
#define DART_T8020_STREAM_COMMAND_INVALIDATE (1u << 20)
#define DART_T8020_STREAM_SELECT             0x34u
#define DART_T8020_ERROR                     0x40u
#define DART_T8020_CONFIG                    0x60u
#define DART_T8020_CONFIG_LOCK               (1u << 15)
#define DART_T8020_ENABLED_STREAMS           0xfcu
#define DART_T8020_TCR_OFF                   0x100u
#define DART_T8020_TCR_TRANSLATE_ENABLE      (1u << 7)
#define DART_T8020_TTBR_OFF                  0x200u
#define DART_T8020_TTBR_VALID                (1u << 31)
#define DART_T8020_TTBR_ADDR_MASK            0x7fffffffu
#define DART_T8020_TTBR_SHIFT                12u
#define DART_T8020_PTE_OFFSET_MASK           0x000000ffffffc000ULL
#define DART_PTE_SUBPAGE_END                 (0xfffULL << 40)
#define DART_PTE_VALID                       0x1ULL
#define DART_T8020_PTE_DISABLE_SP            0x2ULL

static BOOLEAN
AppleBcmDartT8020InvalidateTlb(PUCHAR DartMmio, ULONG Sid, PCSTR LogPrefix)
{
    ULONG iter;

    WRITE_REGISTER_ULONG((PULONG)(DartMmio + DART_T8020_STREAM_SELECT),
                         1u << Sid);
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((PULONG)(DartMmio + DART_T8020_STREAM_COMMAND),
                         DART_T8020_STREAM_COMMAND_INVALIDATE);
    for (iter = 0; iter < 1000u; iter++) {
        if ((READ_REGISTER_ULONG((PULONG)(DartMmio + DART_T8020_STREAM_COMMAND)) &
             DART_T8020_STREAM_COMMAND_BUSY) == 0)
            return TRUE;
        KeStallExecutionProcessor(1);
    }
    DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
              "direct dart,t8020 TLB invalidate timed out on sid=%lu\n", Sid);
    return FALSE;
}

static uint64_t
AppleBcmDartEncodeL1(uint64_t Physical, uint32_t PteFormat)
{
    if (PteFormat == (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T6000)
        return (((Physical >> 14) & 0x3fffffffULL) << 10) | DART_PTE_VALID;
    return (Physical & DART_T8020_PTE_OFFSET_MASK) | DART_PTE_VALID;
}

static uint64_t
AppleBcmDartEncodeLeaf(uint64_t Physical, uint32_t PteFormat)
{
    if (PteFormat == (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T6000) {
        return (((Physical >> 14) & 0x3fffffffULL) << 10) |
               DART_PTE_SUBPAGE_END | DART_PTE_VALID;
    }
    return (Physical & DART_T8020_PTE_OFFSET_MASK) | DART_PTE_SUBPAGE_END |
           DART_T8020_PTE_DISABLE_SP | DART_PTE_VALID;
}

static NTSTATUS
AppleBcmDartDirectMapArena(PAPPLE_BCM_DART_CLIENT Client,
                           PAPPLE_BCM_DART_ARENA Arena,
                           uint64_t AlignedPhysical, uint64_t MappedLength,
                           PCSTR LogPrefix)
{
    const uint64_t granule = NTASI_DART_CLIENT_PAGE_SIZE;
    const uint32_t pteFormat = Client->BypassPteFormat;
    const uint64_t paLimit =
        pteFormat == (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T6000
            ? APPLE_T6000_DART_PA_LIMIT
            : APPLE_T8103_DART_PA_LIMIT;
    const ULONG sid = Client->BypassSid;
    const size_t l1Index = (size_t)(APPLE_BCM_DART_IOVA_BASE >> 25);
    uint64_t pageCount = MappedLength / granule;
    PHYSICAL_ADDRESS dartPa;
    PHYSICAL_ADDRESS lowest;
    PHYSICAL_ADDRESS highest;
    PHYSICAL_ADDRESS boundary;
    PUCHAR dartMmio = NULL;
    PVOID ptBase = NULL;
    uint64_t rawPtPa;
    uint64_t l1Pa;
    uint64_t l2Pa;
    uint64_t msiL2Pa;
    volatile uint64_t *l1Va;
    volatile uint64_t *l2Va;
    volatile uint64_t *msiL2Va;
    SIZE_T ptDelta;
    ULONG config;
    ULONG err;
    ULONG enabled;
    ULONG ttbr0;
    uint64_t i;

    if (Client->BypassDartBase == 0 ||
        pteFormat > (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T6000 ||
        sid > 31u) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "direct DART target is invalid (base=0x%llx sid=%lu "
                  "pte-format=%lu)\n",
                  (unsigned long long)Client->BypassDartBase, sid,
                  (unsigned long)pteFormat);
        return STATUS_INVALID_PARAMETER;
    }
    if (pageCount == 0 ||
        pageCount > (APPLE_BCM_DART_L2_ENTRIES -
                     APPLE_BCM_DART_L2_START_INDEX)) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "direct DART arena too large (%llu pages)\n",
                  (unsigned long long)pageCount);
        return STATUS_INVALID_PARAMETER;
    }
    if (MappedLength > APPLE_BCM_DART_IOVA_LIMIT - APPLE_BCM_DART_IOVA_BASE) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "direct DART arena [0x%llx,+0x%llx) leaves 32-bit IOVA "
                  "space\n",
                  (unsigned long long)APPLE_BCM_DART_IOVA_BASE,
                  (unsigned long long)MappedLength);
        return STATUS_INVALID_PARAMETER;
    }
    if (AlignedPhysical >= paLimit ||
        MappedLength > paLimit - AlignedPhysical) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "direct DART arena PA [0x%llx,+0x%llx) exceeds the %s "
                  "offset field\n",
                  (unsigned long long)AlignedPhysical,
                  (unsigned long long)MappedLength,
                  pteFormat == (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T6000
                      ? "dart,t6000 42-bit"
                      : "dart,t8020 36-bit");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    dartPa.QuadPart = (LONGLONG)Client->BypassDartBase;
    dartMmio = (PUCHAR)MmMapIoSpaceEx(dartPa, APPLE_DART_APCIE0_SIZE,
                                      PAGE_READWRITE | PAGE_NOCACHE);
    if (dartMmio == NULL) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "MmMapIoSpaceEx(dart-apcie0 0x%llx) failed\n",
                  (unsigned long long)Client->BypassDartBase);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    config = READ_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_CONFIG));
    if ((config & DART_T8020_CONFIG_LOCK) != 0) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "direct dart-apcie0 is locked (config=0x%08lx)\n", config);
        MmUnmapIoSpace(dartMmio, APPLE_DART_APCIE0_SIZE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    lowest.QuadPart = 0;
    highest.QuadPart = (LONGLONG)(paLimit - 1u);
    boundary.QuadPart = 0;
    ptBase = MmAllocateContiguousMemorySpecifyCacheNode(
        (SIZE_T)(4u * granule), lowest, highest, boundary, MmNonCached,
        MM_ANY_NODE_OK);
    if (ptBase == NULL) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL, "%s",
                  "failed to allocate direct DART L1/L2/MSI tables\n");
        MmUnmapIoSpace(dartMmio, APPLE_DART_APCIE0_SIZE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(ptBase, (SIZE_T)(4u * granule));

    rawPtPa = (uint64_t)MmGetPhysicalAddress(ptBase).QuadPart;
    l1Pa = (rawPtPa + granule - 1u) & ~(granule - 1u);
    ptDelta = (SIZE_T)(l1Pa - rawPtPa);
    l2Pa = l1Pa + granule;
    msiL2Pa = l2Pa + granule;
    l1Va = (volatile uint64_t *)((PUCHAR)ptBase + ptDelta);
    l2Va = (volatile uint64_t *)((PUCHAR)ptBase + ptDelta + (SIZE_T)granule);
    msiL2Va =
        (volatile uint64_t *)((PUCHAR)ptBase + ptDelta + (SIZE_T)(2u * granule));

    if ((uint64_t)MmGetPhysicalAddress((PVOID)l1Va).QuadPart != l1Pa ||
        (uint64_t)MmGetPhysicalAddress((PVOID)l2Va).QuadPart != l2Pa ||
        (uint64_t)MmGetPhysicalAddress((PVOID)msiL2Va).QuadPart != msiL2Pa) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL, "%s",
                  "direct DART L1/L2/MSI allocation not co-linear\n");
        MmFreeContiguousMemory(ptBase);
        MmUnmapIoSpace(dartMmio, APPLE_DART_APCIE0_SIZE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    l1Va[l1Index] = AppleBcmDartEncodeL1(l2Pa, pteFormat);
    for (i = 0; i < pageCount; i++) {
        uint64_t pa = AlignedPhysical + i * granule;
        l2Va[APPLE_BCM_DART_L2_START_INDEX + i] =
            AppleBcmDartEncodeLeaf(pa, pteFormat);
    }
    msiL2Va[APPLE_BCM_DART_MSI_L2_INDEX] =
        AppleBcmDartEncodeLeaf(APPLE_BCM_DART_MSI_PAGE_BASE, pteFormat);
    l1Va[APPLE_BCM_DART_MSI_L1_INDEX] =
        AppleBcmDartEncodeL1(msiL2Pa, pteFormat);
    KeMemoryBarrier();

    err = READ_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_ERROR));
    if (err != 0)
        WRITE_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_ERROR), err);

    WRITE_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_TCR_OFF + 4u * sid), 0);
    ttbr0 = DART_T8020_TTBR_VALID |
            ((ULONG)(l1Pa >> DART_T8020_TTBR_SHIFT) & DART_T8020_TTBR_ADDR_MASK);
    WRITE_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 0u),
                         ttbr0);
    WRITE_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 4u),
                         0);
    WRITE_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 8u),
                         0);
    WRITE_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 12u),
                         0);

    enabled = READ_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_ENABLED_STREAMS));
    WRITE_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_ENABLED_STREAMS),
                         enabled | (1u << sid));
    WRITE_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_TCR_OFF + 4u * sid),
                         DART_T8020_TCR_TRANSLATE_ENABLE);

    if (!AppleBcmDartT8020InvalidateTlb(dartMmio, sid, LogPrefix)) {
        BOOLEAN flushed;

        WRITE_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_TCR_OFF + 4u * sid),
                             0);
        WRITE_REGISTER_ULONG(
            (PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 0u), 0);
        WRITE_REGISTER_ULONG(
            (PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 4u), 0);
        WRITE_REGISTER_ULONG(
            (PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 8u), 0);
        WRITE_REGISTER_ULONG(
            (PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 12u), 0);
        flushed = AppleBcmDartT8020InvalidateTlb(dartMmio, sid, LogPrefix);
        MmUnmapIoSpace(dartMmio, APPLE_DART_APCIE0_SIZE);
        if (flushed) {
            MmFreeContiguousMemory(ptBase);
        } else {
            DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                      "direct dart-apcie0 sid=%lu TLB teardown flush timed out; "
                      "retaining PT pages (l1=0x%llx)\n",
                      sid, (unsigned long long)l1Pa);
        }
        return STATUS_IO_TIMEOUT;
    }

    Arena->DirectDartMmio = dartMmio;
    Arena->DirectDartPtBase = ptBase;
    Arena->DirectDartSid = sid;
    Arena->DirectDartActive = TRUE;
    Arena->Iova = APPLE_BCM_DART_IOVA_BASE;

    DARTC_LOG(LogPrefix, DPFLTR_INFO_LEVEL,
              "direct dart-apcie0 base=0x%llx sid=%lu pte=%s mapped "
              "iova=0x%llx -> pa=0x%llx len=0x%llx (l1=0x%llx l2=0x%llx "
              "msi-l2=0x%llx ttbr0=0x%08lx msi-page=0x%llx)\n",
              (unsigned long long)Client->BypassDartBase, sid,
              pteFormat == (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T6000
                  ? "t6000"
                  : "t8020",
              (unsigned long long)Arena->Iova,
              (unsigned long long)AlignedPhysical,
              (unsigned long long)MappedLength,
              (unsigned long long)l1Pa, (unsigned long long)l2Pa,
              (unsigned long long)msiL2Pa, ttbr0,
              (unsigned long long)APPLE_BCM_DART_MSI_PAGE_BASE);
    return STATUS_SUCCESS;
}

static BOOLEAN
AppleBcmDartDirectUnmapArena(PAPPLE_BCM_DART_ARENA Arena, PCSTR LogPrefix)
{
    const ULONG sid = Arena->DirectDartSid;
    PUCHAR dartMmio = (PUCHAR)Arena->DirectDartMmio;
    BOOLEAN flushed = TRUE;

    if (dartMmio != NULL) {
        WRITE_REGISTER_ULONG((PULONG)(dartMmio + DART_T8020_TCR_OFF + 4u * sid),
                             0);
        WRITE_REGISTER_ULONG(
            (PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 0u), 0);
        WRITE_REGISTER_ULONG(
            (PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 4u), 0);
        WRITE_REGISTER_ULONG(
            (PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 8u), 0);
        WRITE_REGISTER_ULONG(
            (PULONG)(dartMmio + DART_T8020_TTBR_OFF + 16u * sid + 12u), 0);
        flushed = AppleBcmDartT8020InvalidateTlb(dartMmio, sid, LogPrefix);
        MmUnmapIoSpace(dartMmio, APPLE_DART_APCIE0_SIZE);
        Arena->DirectDartMmio = NULL;
    }
    if (flushed && Arena->DirectDartPtBase != NULL) {
        MmFreeContiguousMemory(Arena->DirectDartPtBase);
        Arena->DirectDartPtBase = NULL;
    }
    Arena->DirectDartActive = FALSE;
    return flushed;
}

/* ==========================================================================
 * Transport
 * ========================================================================== */

/*
 * One synchronous internal-IOCTL round trip. `Reply` is always fully populated
 * on STATUS_SUCCESS, including when the provider refused the operation -- the
 * refusal reason is in Reply->core_status. Callers must therefore check both
 * the NTSTATUS and the core status, which is why this helper returns the
 * NTSTATUS and leaves the core status to the caller rather than folding them
 * together and losing information.
 */
static NTSTATUS
AppleBcmDartSend(PAPPLE_BCM_DART_CLIENT Client,
                 const struct ntasi_dart_client_request *Request,
                 struct ntasi_dart_client_reply *Reply, PCSTR LogPrefix)
{
    WDF_MEMORY_DESCRIPTOR input;
    WDF_MEMORY_DESCRIPTOR output;
    ULONG_PTR bytesReturned = 0;
    NTSTATUS status;

    Client->ReplyReceived = FALSE;
    if (Client->Target == NULL || !Client->TargetOpen) {
        Client->LastTransportStatus = STATUS_INVALID_DEVICE_STATE;
        return STATUS_INVALID_DEVICE_STATE;
    }

    RtlZeroMemory(Reply, sizeof(*Reply));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&input, (PVOID)Request,
                                      (ULONG)sizeof(*Request));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&output, Reply, (ULONG)sizeof(*Reply));

    /*
     * Internal, not public: IRP_MJ_INTERNAL_DEVICE_CONTROL is unreachable from
     * user mode, so the "restricted kernel interface" requirement is enforced
     * by the I/O manager. (The superseded Bluetooth-only proposal used
     * WdfIoTargetSendIoctlSynchronously, i.e. a public IOCTL.)
     */
    status = WdfIoTargetSendInternalIoctlSynchronously(
        Client->Target, NULL, IOCTL_NTASI_DART_CLIENT_REQUEST, &input, &output,
        NULL, &bytesReturned);
    Client->LastTransportStatus = status;
    if (!NT_SUCCESS(status)) {
        /*
         * NO REPLY EXISTS. The provider never got to run its own code, so
         * nothing here is a refusal. 0xC0000010 specifically means WDF
         * completed the IRP before dispatch because the provider has no queue
         * configured for IRP_MJ_INTERNAL_DEVICE_CONTROL -- see
         * AppleDartClientServer.c's WdfDeviceConfigureRequestDispatching call
         * and the provider's own client_dispatch_marker telemetry field.
         */
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "opcode=%u transport failure 0x%08lx -- NO reply was "
                  "produced, so this is NOT a refusal by the provider. "
                  "0xC0000010 here means the provider published its interface "
                  "but has no route for IRP_MJ_INTERNAL_DEVICE_CONTROL, so WDF "
                  "completed the request before AppleDart's handler ran. Read "
                  "AppleDart's AppleDartStartTelemetryV1: "
                  "client_dispatch_marker (offset 208) is 'DSPQ' when the "
                  "route exists, and client_ioctl_entries (offset 156) counts "
                  "requests that actually reached the handler\n",
                  Request->header.opcode, status);
        return status;
    }
    if (bytesReturned != sizeof(*Reply)) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "opcode=%u returned %Iu bytes, expected %Iu -- ABI "
                  "mismatch with the provider\n",
                  Request->header.opcode, (SIZE_T)bytesReturned,
                  sizeof(*Reply));
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Client->ReplyReceived = TRUE;
    Client->ProviderFlags = Reply->provider_flags;
    return STATUS_SUCCESS;
}

static VOID
AppleBcmDartRecordStatus(PAPPLE_BCM_DART_CLIENT Client, int CoreStatus)
{
    Client->LastCoreStatus = CoreStatus;
    Client->LastCoreStatusText = ntasi_dart_client_status_text(CoreStatus);
}

/* ==========================================================================
 * Provider discovery
 * ========================================================================== */

/*
 * Interface-arrival callback. Only signals the event; all real work happens on
 * the waiting PrepareHardware thread, so nothing here needs to be reentrant or
 * to know anything about the driver's bring-up state.
 */
static NTSTATUS
AppleBcmDartInterfaceChange(PVOID NotificationStructure, PVOID Context)
{
    DEVICE_INTERFACE_CHANGE_NOTIFICATION *notification =
        (DEVICE_INTERFACE_CHANGE_NOTIFICATION *)NotificationStructure;
    PAPPLE_BCM_DART_CLIENT client = (PAPPLE_BCM_DART_CLIENT)Context;

    if (notification != NULL && client != NULL &&
        IsEqualGUID(&notification->Event, &GUID_DEVICE_INTERFACE_ARRIVAL)) {
        KeSetEvent(&client->ProviderArrived, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_SUCCESS;
}

/* Attempts one open of the first published instance. STATUS_NOT_FOUND means
 * "no instance yet", which is the only status the caller retries on. */
static NTSTATUS
AppleBcmDartTryOpen(PAPPLE_BCM_DART_CLIENT Client, PCSTR LogPrefix)
{
    PZZWSTR symbolicLinkList = NULL;
    UNICODE_STRING targetName;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    NTSTATUS status;

    status = IoGetDeviceInterfaces(&AppleBcmDartClientInterfaceGuid, NULL, 0,
                                   &symbolicLinkList);
    if (!NT_SUCCESS(status)) {
        Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_INTERFACE_ABSENT;
        return STATUS_NOT_FOUND;
    }
    if (symbolicLinkList == NULL || symbolicLinkList[0] == L'\0') {
        if (symbolicLinkList != NULL)
            ExFreePool(symbolicLinkList);
        Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_INTERFACE_ABSENT;
        return STATUS_NOT_FOUND;
    }

    RtlInitUnicodeString(&targetName, symbolicLinkList);
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&openParams, &targetName,
                                                STANDARD_RIGHTS_ALL);
    status = WdfIoTargetOpen(Client->Target, &openParams);
    ExFreePool(symbolicLinkList);
    if (!NT_SUCCESS(status)) {
        Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_TARGET_OPEN_FAILED;
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "WdfIoTargetOpen on the DART provider failed 0x%08lx\n",
                  status);
        return status;
    }
    Client->TargetOpen = TRUE;
    Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_TARGET_OPEN;
    return STATUS_SUCCESS;
}

static BOOLEAN
AppleBcmDartReadBypassOverride(WDFDEVICE Device)
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_BCM_DART_REG_DART_BYPASS);
    WDFKEY key;
    ULONG value = 0;
    NTSTATUS status;

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(status)) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &valueName, &value)))
            value = 0;
        WdfRegistryClose(key);
    }
    return value != 0;
}

VOID
AppleBcmDartClientSetBypassTarget(PAPPLE_BCM_DART_CLIENT Client,
                                  uint64_t DartBase, uint32_t Sid,
                                  uint32_t PteFormat)
{
    if (Client == NULL || !Client->BypassMode)
        return;
    Client->BypassDartBase = DartBase;
    Client->BypassSid = Sid;
    Client->BypassPteFormat = PteFormat;
}

NTSTATUS
AppleBcmDartClientOpen(WDFDEVICE Device, PAPPLE_BCM_DART_CLIENT Client,
                       PCSTR LogPrefix)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    LARGE_INTEGER timeout;
    NTSTATUS status;

    RtlZeroMemory(Client, sizeof(*Client));
    Client->Device = Device;
    Client->CacheType = MmCached;
    /* Recorded from the same CTL_CODE expression the send uses, so a client's
     * persisted record carries the value THIS binary issues rather than a
     * constant transcribed alongside it. */
    Client->IoControlCode = (uint32_t)IOCTL_NTASI_DART_CLIENT_REQUEST;
    Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_NOT_ATTEMPTED;
    KeInitializeEvent(&Client->ProviderArrived, NotificationEvent, FALSE);

    if (AppleBcmDartReadBypassOverride(Device)) {
        Client->BypassMode = TRUE;
        Client->TargetOpen = TRUE;
        Client->BypassDartBase = APPLE_BCM_DART_T8020_APCIE0_PA;
        Client->BypassSid = APPLE_T8103_DART_WIFI_SID;
        Client->BypassPteFormat = (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T8020;
        DARTC_LOG(LogPrefix, DPFLTR_INFO_LEVEL, "%s",
                  "DartBypass=1 configured; using direct coherent physical DMA\n");
        return STATUS_SUCCESS;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    status = WdfIoTargetCreate(Device, &attributes, &Client->Target);
    if (!NT_SUCCESS(status)) {
        Client->LastStep =
            (uint8_t)NTASI_DART_CLIENT_STEP_TARGET_CREATE_FAILED;
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "WdfIoTargetCreate failed 0x%08lx\n", status);
        return status;
    }

    /*
     * Arm the arrival notification BEFORE the first open attempt, so the
     * provider cannot appear in the window between a failed probe and the
     * wait. PNPNOTIFY_..._INCLUDE_EXISTING_INTERFACES additionally makes the
     * callback fire for an already-published instance, which closes the same
     * race from the other side.
     */
    status = IoRegisterPlugPlayNotification(
        EventCategoryDeviceInterfaceChange,
        PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
        (PVOID)&AppleBcmDartClientInterfaceGuid,
        WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(Device)),
        AppleBcmDartInterfaceChange, Client, &Client->NotificationHandle);
    if (!NT_SUCCESS(status)) {
        /* Not fatal: fall back to a single probe. Losing the notification only
         * costs the ability to wait, not the ability to work when the provider
         * is already up. */
        DARTC_LOG(LogPrefix, DPFLTR_WARNING_LEVEL,
                  "IoRegisterPlugPlayNotification failed 0x%08lx; cannot wait "
                  "for a late DART provider\n",
                  status);
        Client->NotificationHandle = NULL;
    }

    status = AppleBcmDartTryOpen(Client, LogPrefix);
    if (status != STATUS_NOT_FOUND)
        goto Done;

    if (Client->NotificationHandle == NULL) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL, "%s",
                  "no DART provider interface is published and no arrival "
                  "notification is armed; DMA cannot be set up\n");
        status = STATUS_DEVICE_NOT_READY;
        goto Done;
    }

    DARTC_LOG(LogPrefix, DPFLTR_INFO_LEVEL,
              "DART provider not yet published; waiting up to %lu ms (PnP "
              "gives no start ordering between AppleDart's ACPI node and this "
              "PCI function)\n",
              APPLE_BCM_DART_PROVIDER_WAIT_MS);

    timeout.QuadPart = -((LONGLONG)APPLE_BCM_DART_PROVIDER_WAIT_MS * 10 * 1000);
    status = KeWaitForSingleObject(&Client->ProviderArrived, Executive,
                                   KernelMode, FALSE, &timeout);
    if (status == STATUS_TIMEOUT) {
        Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_ARRIVAL_TIMEOUT;
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "no DART provider appeared within %lu ms. AppleDart.sys is "
                  "either not installed, not started, or failed its own "
                  "wireless-handoff validation -- check its log for a "
                  "'descriptor rejected' or 'inherited SID-1 validation "
                  "failed' line. DMA stays blocked; this is not a silent "
                  "failure\n",
                  APPLE_BCM_DART_PROVIDER_WAIT_MS);
        status = STATUS_DEVICE_NOT_READY;
        goto Done;
    }
    status = AppleBcmDartTryOpen(Client, LogPrefix);
    if (status == STATUS_NOT_FOUND) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL, "%s",
                  "DART provider signalled arrival but publishes no openable "
                  "instance\n");
        status = STATUS_DEVICE_NOT_READY;
    }

Done:
    if (NT_SUCCESS(status)) {
        DARTC_LOG(LogPrefix, DPFLTR_INFO_LEVEL, "%s",
                  "DART provider interface opened\n");
    } else if (Client->Target != NULL) {
        WdfObjectDelete(Client->Target);
        Client->Target = NULL;
        if (Client->NotificationHandle != NULL) {
            IoUnregisterPlugPlayNotificationEx(Client->NotificationHandle);
            Client->NotificationHandle = NULL;
        }
    }
    return status;
}

/* ==========================================================================
 * Acquire
 * ========================================================================== */

static MEMORY_CACHING_TYPE
AppleBcmDartReadCacheOverride(WDFDEVICE Device, PCSTR LogPrefix)
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_BCM_DART_REG_DMA_CACHED);
    WDFKEY key;
    ULONG value = 1;
    NTSTATUS status;

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(status)) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &valueName, &value)))
            value = 1;
        WdfRegistryClose(key);
    }
    DARTC_LOG(LogPrefix, DPFLTR_INFO_LEVEL,
              "DMA arena cache attribute: %s (T6020 pcie0 is dma-coherent, so "
              "cached is correct; set DmaCached=0 on the device key to test "
              "the non-cached hypothesis if DMA looks corrupt)\n",
              value != 0 ? "MmCached" : "MmNonCached");
    return value != 0 ? MmCached : MmNonCached;
}

NTSTATUS
AppleBcmDartClientAcquire(PAPPLE_BCM_DART_CLIENT Client, uint32_t Rid,
                          uint32_t Sid, PCSTR LogPrefix)
{
    struct ntasi_dart_client_request request;
    struct ntasi_dart_client_reply reply;
    NTSTATUS status;
    int coreStatus;

    Client->RequestedRid = Rid;
    Client->RequestedSid = Sid;

    if (Client->BypassMode) {
        Client->Token = 1;
        Client->Acquired = TRUE;
        Client->ReleaseConfirmed = TRUE;
        Client->Rid = Rid;
        Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_ACQUIRED;
        Client->PartitionBase = 0;
        Client->PartitionLength = NTASI_DART_CLIENT_PA_LIMIT;
        Client->MsiDoorbellIova = NTASI_APPLE_BCM_MSI_DOORBELL_IOVA;
        Client->PageShift = NTASI_DART_CLIENT_PAGE_SHIFT;
        Client->PaWidth = NTASI_DART_CLIENT_PA_WIDTH;
        Client->ProviderSid = Sid;
        Client->CacheType = AppleBcmDartReadCacheOverride(Client->Device,
                                                           LogPrefix);
        DARTC_LOG(LogPrefix, DPFLTR_INFO_LEVEL,
                  "DART bypass active: rid=0x%x sid=%u direct PA DMA\n",
                  Rid, Sid);
        return STATUS_SUCCESS;
    }

    ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_ACQUIRE);
    request.rid = Rid;
    request.sid = Sid;

    status = AppleBcmDartSend(Client, &request, &reply, LogPrefix);
    if (!NT_SUCCESS(status)) {
        /*
         * Two distinct histories, both of which used to arrive here as one
         * NTSTATUS. Neither is a refusal: no reply was produced at all, so
         * the provider's own code never ran on this request.
         */
        Client->LastStep =
            status == STATUS_DEVICE_PROTOCOL_ERROR
                ? (uint8_t)NTASI_DART_CLIENT_STEP_ACQUIRE_SHORT_REPLY
                : (uint8_t)NTASI_DART_CLIENT_STEP_ACQUIRE_TRANSPORT_FAILED;
        return status;
    }

    /*
     * A malformed reply and a refusal are separated here rather than folded
     * together. They were folded before, which meant a client could not say
     * whether the provider had answered at all -- and "the provider answered
     * and refused" is the ONLY history in which a sharing/ordering question
     * (e.g. "is RID 0x101 being rejected because RID 0x100 already holds a
     * client?") is even on the table. That refusal is core status -43.
     */
    coreStatus = ntasi_dart_client_validate_reply(&reply, sizeof(reply),
                                                  NTASI_DART_CLIENT_OP_ACQUIRE);
    if (coreStatus != NTASI_DART_CLIENT_OK) {
        AppleBcmDartRecordStatus(Client, coreStatus);
        Client->LastStep =
            (uint8_t)NTASI_DART_CLIENT_STEP_ACQUIRE_MALFORMED_REPLY;
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "acquire(rid=0x%x sid=%u) reply failed validation: %s "
                  "(status=%d)\n",
                  Rid, Sid, Client->LastCoreStatusText, coreStatus);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    coreStatus = reply.core_status;
    AppleBcmDartRecordStatus(Client, coreStatus);
    if (coreStatus != NTASI_DART_CLIENT_OK) {
        Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_ACQUIRE_REFUSED;
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "acquire(rid=0x%x sid=%u) REFUSED by the provider (it did "
                  "answer): %s (core=%d, provider-flags=0x%x)\n",
                  Rid, Sid, Client->LastCoreStatusText, coreStatus,
                  Client->ProviderFlags);
        return coreStatus == NTASI_DART_CLIENT_ERR_NOT_READY
                   ? STATUS_DEVICE_NOT_READY
                   : STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * The provider has committed the lease at this point. Record its token
     * before doing any client-side geometry checks so every later failure is
     * visible to AppleBcmDartClientClose and therefore sends RELEASE. Keeping
     * Acquired false until the very end leaked RID 0x101 when a validation
     * failed: the provider retained the lease, Close believed there was
     * nothing to release, and every subsequent Bluetooth start received
     * ERR_DUPLICATE.
     */
    Client->Token = reply.token;
    Client->Acquired = TRUE;
    Client->ReleaseConfirmed = FALSE;
    Client->Rid = Rid;

    /*
     * Cross-check the provider's self-described geometry against this build's
     * own constants. A provider that disagrees about the granule or the PA
     * width is not a provider this client knows how to talk to, and trusting
     * it would silently produce wrong PTEs -- exactly the "never trust a
     * header you cannot corroborate" failure mode.
     */
    if (reply.page_shift != NTASI_DART_CLIENT_PAGE_SHIFT ||
        reply.pa_width != NTASI_DART_CLIENT_PA_WIDTH) {
        Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_GEOMETRY_MISMATCH;
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "provider geometry disagrees with this build: page_shift "
                  "%u (expected %u), pa_width %u (expected %u)\n",
                  reply.page_shift, NTASI_DART_CLIENT_PAGE_SHIFT,
                  reply.pa_width, NTASI_DART_CLIENT_PA_WIDTH);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    if (reply.partition_length == 0 || reply.token == 0) {
        Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_GEOMETRY_MISMATCH;
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL, "%s",
                  "provider returned an empty partition or a zero token\n");
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    Client->LastStep = (uint8_t)NTASI_DART_CLIENT_STEP_ACQUIRED;
    Client->PartitionBase = reply.partition_base;
    Client->PartitionLength = reply.partition_length;
    Client->MsiDoorbellIova = reply.msi_doorbell_iova;
    Client->PageShift = reply.page_shift;
    Client->PaWidth = reply.pa_width;
    Client->ProviderSid = reply.provider_sid;
    Client->CacheType = AppleBcmDartReadCacheOverride(Client->Device,
                                                       LogPrefix);

    DARTC_LOG(LogPrefix, DPFLTR_INFO_LEVEL,
              "DART client acquired: rid=0x%x sid=%u usable IOVA "
              "[0x%llx,+0x%llx) granule=%u KiB pa-width=%u msi-doorbell-iova="
              "0x%llx\n",
              Rid, reply.provider_sid,
              (unsigned long long)Client->PartitionBase,
              (unsigned long long)Client->PartitionLength,
              (1u << reply.page_shift) / 1024u, reply.pa_width,
              (unsigned long long)Client->MsiDoorbellIova);

    /*
     * The last piece of the DART/MSI ABI that nothing else checks.
     *
     * A message-signaled interrupt is a posted memory write issued BY THE
     * ENDPOINT, so the DART translates it exactly like any other DMA. Three
     * independent components have to agree on one number for a message to
     * land: the HAL extension publishes it as the line record's MsiAddress
     * (which is what pci.sys writes into the endpoint's MSI capability), the
     * DART runtime installs the PTE that makes that IOVA resolve to the AIC
     * doorbell, and this client is the only place that ever sees both sides.
     *
     * A mismatch is not fatal to DMA -- the arena still works and the radio
     * can still be driven by polling -- so this refuses to fail the acquire.
     * It is logged at ERROR level because the symptom it produces downstream
     * is indistinguishable from dead firmware: the device signals, the DART
     * faults the write, the HAL never sees a line, and every bounded wait
     * times out with the device apparently healthy.
     */
    if (Client->MsiDoorbellIova == 0) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL, "%s",
                  "the provider reports NO MSI doorbell IOVA. Message-signaled "
                  "interrupts cannot be delivered to this function: whatever "
                  "address pci.sys programs into the MSI capability will have "
                  "no PTE in the SID-1 domain and every message will fault in "
                  "the DART. DMA itself is unaffected\n");
    } else if (Client->MsiDoorbellIova != NTASI_APPLE_BCM_MSI_DOORBELL_IOVA) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "MSI doorbell IOVA MISMATCH: the DART provider maps the "
                  "doorbell at 0x%llx but this build expects 0x%llx, which is "
                  "the address the HAL extension publishes and therefore the "
                  "address pci.sys will program into the endpoint. One of the "
                  "two moved without the other. Until they agree, every "
                  "message-signaled interrupt from this function faults in the "
                  "DART and is dropped silently\n",
                  (unsigned long long)Client->MsiDoorbellIova,
                  (unsigned long long)NTASI_APPLE_BCM_MSI_DOORBELL_IOVA);
    }
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Arenas
 * ========================================================================== */

NTSTATUS
AppleBcmDartArenaCreate(PAPPLE_BCM_DART_CLIENT Client,
                        PAPPLE_BCM_DART_ARENA Arena, SIZE_T Length,
                        PCSTR LogPrefix)
{
    const uint64_t granule = NTASI_DART_CLIENT_PAGE_SIZE;
    const uint64_t paLimit =
        (Client->BypassMode &&
         Client->BypassPteFormat == (uint32_t)APPLE_BCM_DART_BYPASS_PTE_T8020)
            ? APPLE_T8103_DART_PA_LIMIT
            : NTASI_DART_CLIENT_PA_LIMIT;
    PHYSICAL_ADDRESS lowest;
    PHYSICAL_ADDRESS highest;
    PHYSICAL_ADDRESS boundary;
    struct ntasi_dart_client_request request;
    struct ntasi_dart_client_reply reply;
    uint64_t mappedLength;
    uint64_t rawPhysical;
    uint64_t alignedPhysical;
    SIZE_T delta;
    NTSTATUS status;
    int coreStatus;

    RtlZeroMemory(Arena, sizeof(*Arena));
    if (!Client->Acquired)
        return STATUS_INVALID_DEVICE_STATE;
    if (Length == 0)
        return STATUS_INVALID_PARAMETER;

    mappedLength = ((uint64_t)Length + granule - 1u) & ~(granule - 1u);
    if (mappedLength > Client->PartitionLength) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "arena of 0x%llx bytes exceeds this client's usable "
                  "partition of 0x%llx\n",
                  (unsigned long long)mappedLength,
                  (unsigned long long)Client->PartitionLength);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /*
     * Over-allocate by one granule so a 16-KiB-aligned sub-range always exists
     * inside the contiguous block. MmAllocateContiguousMemorySpecifyCacheNode's
     * BoundaryAddressMultiple constrains crossing, not alignment, and Windows'
     * ARM64 page size is 4 KiB, so alignment cannot simply be assumed.
     */
    lowest.QuadPart = 0;
    /*
     * Enforce the DART's 42-bit PA ceiling at allocation time. This is the
     * Linux/PARAMS3 value (io-pgtable-dart.c APPLE_DART2_PADDR_MASK ==
     * GENMASK_ULL(37,10), shift 4 => physical bit 41 is the top), which is
     * stricter than m1n1's GENMASK(39,10) encoder would accept. Failing here
     * with STATUS_INSUFFICIENT_RESOURCES beats discovering the truncation as
     * mysterious DMA into the wrong DRAM page.
     */
    highest.QuadPart = (LONGLONG)(paLimit - 1u);
    boundary.QuadPart = 0;

    Arena->RawLength = (SIZE_T)mappedLength + (SIZE_T)granule;
    Arena->BaseVirtual = MmAllocateContiguousMemorySpecifyCacheNode(
        Arena->RawLength, lowest, highest, boundary, Client->CacheType,
        MM_ANY_NODE_OK);
    if (Arena->BaseVirtual == NULL) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "MmAllocateContiguousMemorySpecifyCacheNode(0x%Ix, below "
                  "2^%u) failed\n",
                  Arena->RawLength, NTASI_DART_CLIENT_PA_WIDTH);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Arena->CacheType = Client->CacheType;
    RtlZeroMemory(Arena->BaseVirtual, Arena->RawLength);

    rawPhysical = (uint64_t)MmGetPhysicalAddress(Arena->BaseVirtual).QuadPart;
    alignedPhysical = (rawPhysical + granule - 1u) & ~(granule - 1u);
    delta = (SIZE_T)(alignedPhysical - rawPhysical);
    /*
     * The block is physically contiguous, so the same byte offset applies to
     * the virtual address. Verify that rather than assume it: re-reading the
     * physical address of the adjusted VA catches a non-contiguous or
     * differently-mapped allocation immediately instead of letting the device
     * DMA somewhere unrelated.
     */
    Arena->AlignedVirtual = (PUCHAR)Arena->BaseVirtual + delta;
    Arena->AlignedPhysical = alignedPhysical;
    if ((uint64_t)MmGetPhysicalAddress(Arena->AlignedVirtual).QuadPart !=
        alignedPhysical) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL, "%s",
                  "contiguous allocation is not virtually/physically "
                  "co-linear; refusing to map it\n");
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto FailFree;
    }
    /* Confirm the whole mapped range stayed under the PA ceiling. */
    if (alignedPhysical >= paLimit ||
        mappedLength > paLimit - alignedPhysical) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "arena physical range [0x%llx,+0x%llx) crosses the DART's "
                  "42-bit PA ceiling\n",
                  (unsigned long long)alignedPhysical,
                  (unsigned long long)mappedLength);
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto FailFree;
    }

    if (Client->BypassMode) {
        status = AppleBcmDartDirectMapArena(Client, Arena, alignedPhysical,
                                            mappedLength, LogPrefix);
        if (!NT_SUCCESS(status)) {
            if (status == STATUS_IO_TIMEOUT)
                goto FailLeak;
            goto FailFree;
        }
        Arena->Length = mappedLength;
        Arena->Offset = 0;
        Arena->Mapped = TRUE;
        DARTC_LOG(LogPrefix, DPFLTR_INFO_LEVEL,
                  "bypass arena ready: va=%p pa=0x%llx iova=0x%llx len=0x%llx\n",
                  Arena->AlignedVirtual, (unsigned long long)alignedPhysical,
                  (unsigned long long)Arena->Iova,
                  (unsigned long long)Arena->Length);
        return STATUS_SUCCESS;
    }

    ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_MAP);
    request.token = Client->Token;
    request.physical_address = alignedPhysical;
    request.length = mappedLength;
    status = AppleBcmDartSend(Client, &request, &reply, LogPrefix);
    if (!NT_SUCCESS(status)) {
        /*
         * A transport failure produced NO reply: the provider's code never
         * ran, no PTEs were written, and freeing is safe. A short reply
         * (STATUS_DEVICE_PROTOCOL_ERROR) is the opposite: the provider DID
         * run but speaks a different ABI, so what it did with the request is
         * unknowable by definition -- the memory must be leaked, not freed.
         */
        if (status == STATUS_DEVICE_PROTOCOL_ERROR)
            goto FailLeak;
        goto FailFree;
    }

    coreStatus = ntasi_dart_client_validate_map_reply(
        &reply, sizeof(reply), mappedLength, Client->PartitionBase,
        Client->PartitionLength);
    AppleBcmDartRecordStatus(Client, coreStatus);
    if (coreStatus != NTASI_DART_CLIENT_OK) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "map(pa=0x%llx len=0x%llx) rejected: %s (status=%d, "
                  "returned iova=0x%llx len=0x%llx)\n",
                  (unsigned long long)alignedPhysical,
                  (unsigned long long)mappedLength,
                  Client->LastCoreStatusText, coreStatus,
                  (unsigned long long)reply.iova,
                  (unsigned long long)reply.length);
        status = coreStatus == NTASI_DART_CLIENT_ERR_NOT_READY
                     ? STATUS_DEVICE_NOT_READY
                     : STATUS_DEVICE_CONFIGURATION_ERROR;
        /*
         * A structurally-valid reply that says anything but OK is a genuine
         * REFUSAL: the provider ran, answered, and installed nothing, so the
         * memory is safe to free. Anything else in here means the provider
         * ran but cannot be believed -- either the reply is not even shaped
         * like a MAP reply (ABI mismatch, side effects unknowable), or it
         * claims OK for an IOVA this client refuses to program into the
         * device. Both may have live PTEs, so retraction must be CONFIRMED
         * before the memory can be freed, exactly as in ArenaDestroy.
         */
        if (ntasi_dart_client_validate_reply(&reply, sizeof(reply),
                                             NTASI_DART_CLIENT_OP_MAP) !=
            NTASI_DART_CLIENT_OK)
            goto FailLeak;
        if (reply.core_status != NTASI_DART_CLIENT_OK)
            goto FailFree;
        /*
         * core_status == OK but the IOVA failed client-side validation: the
         * provider believes it mapped [reply.iova,+reply.length). Attempt to
         * retract that mapping -- guarded by the same alignment sanity the
         * UNMAP opcode itself demands, so a wild IOVA is never sent -- and
         * free only if the provider CONFIRMS the retraction.
         */
        if ((reply.iova & (granule - 1u)) == 0 && reply.length != 0 &&
            (reply.length & (granule - 1u)) == 0 &&
            reply.length <= UINT64_MAX - reply.iova) {
            struct ntasi_dart_client_reply unmapReply;

            ntasi_dart_client_request_init(&request,
                                           NTASI_DART_CLIENT_OP_UNMAP);
            request.token = Client->Token;
            request.iova = reply.iova;
            request.length = reply.length;
            if (NT_SUCCESS(AppleBcmDartSend(Client, &request, &unmapReply,
                                            LogPrefix)) &&
                unmapReply.core_status == NTASI_DART_CLIENT_OK)
                goto FailFree; /* retraction confirmed */
        }
        goto FailLeak;
    }

    Arena->Iova = reply.iova;
    Arena->Length = mappedLength;
    Arena->Offset = 0;
    Arena->Mapped = TRUE;
    DARTC_LOG(LogPrefix, DPFLTR_INFO_LEVEL,
              "arena mapped: va=%p pa=0x%llx iova=0x%llx len=0x%llx\n",
              Arena->AlignedVirtual, (unsigned long long)alignedPhysical,
              (unsigned long long)Arena->Iova,
              (unsigned long long)Arena->Length);
    return STATUS_SUCCESS;

FailFree:
    MmFreeContiguousMemory(Arena->BaseVirtual);
    RtlZeroMemory(Arena, sizeof(*Arena));
    return status;

FailLeak:
    /*
     * The provider may still hold PTEs into this memory and retraction was
     * not confirmed. Leak the arena deliberately and say so -- a leak is
     * recoverable, DMA into reused memory is not (same doctrine as
     * ArenaDestroy's unmap-failure path).
     */
    DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
              "map reply cannot be trusted and PTE retraction is not "
              "confirmed (va=%p pa=0x%llx len=0x%llx); intentionally LEAKING "
              "this arena rather than freeing memory the DART may still "
              "translate to\n",
              Arena->BaseVirtual, (unsigned long long)alignedPhysical,
              (unsigned long long)mappedLength);
    RtlZeroMemory(Arena, sizeof(*Arena));
    return status;
}

VOID
AppleBcmDartArenaDestroy(PAPPLE_BCM_DART_CLIENT Client,
                         PAPPLE_BCM_DART_ARENA Arena, PCSTR LogPrefix)
{
    if (Arena->DirectDartActive || Arena->DirectDartMmio != NULL ||
        Arena->DirectDartPtBase != NULL) {
        BOOLEAN flushed = AppleBcmDartDirectUnmapArena(Arena, LogPrefix);
        if (flushed && Arena->BaseVirtual != NULL)
            MmFreeContiguousMemory(Arena->BaseVirtual);
        RtlZeroMemory(Arena, sizeof(*Arena));
        return;
    }
    if (Arena->Mapped && Client->Acquired) {
        struct ntasi_dart_client_request request;
        struct ntasi_dart_client_reply reply;
        NTSTATUS status;

        ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_UNMAP);
        request.token = Client->Token;
        request.iova = Arena->Iova;
        request.length = Arena->Length;
        status = AppleBcmDartSend(Client, &request, &reply, LogPrefix);
        if (!NT_SUCCESS(status) || reply.core_status != NTASI_DART_CLIENT_OK) {
            /*
             * The memory must NOT be freed if the provider still has PTEs
             * pointing at it: the device could DMA into pages that have been
             * handed back to the system. Leak the arena deliberately and say
             * so -- a leak is recoverable, DMA into reused memory is not.
             */
            DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                      "unmap(iova=0x%llx len=0x%llx) failed (0x%08lx, "
                      "core=%d %s); intentionally LEAKING this arena rather "
                      "than freeing memory the DART may still translate to\n",
                      (unsigned long long)Arena->Iova,
                      (unsigned long long)Arena->Length, status,
                      reply.core_status,
                      ntasi_dart_client_status_text(reply.core_status));
            RtlZeroMemory(Arena, sizeof(*Arena));
            return;
        }
        Arena->Mapped = FALSE;
    }
    /*
     * Destroy-after-Close: Acquired is gone, so no UNMAP can be sent. Only a
     * RELEASE the provider CONFIRMED proves the PTEs were retracted; without
     * that confirmation the memory must be leaked, never freed. (Both drivers
     * order Destroy before Close -- see the contract on this function's
     * declaration -- so this is the fail-safe for the unsafe order, not a
     * path they take.)
     */
    if (Arena->Mapped && !Client->ReleaseConfirmed) {
        DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                  "arena (iova=0x%llx len=0x%llx) is still mapped and "
                  "neither a confirmed unmap nor a confirmed release "
                  "retracted its PTEs; intentionally LEAKING it rather than "
                  "freeing memory the DART may still translate to\n",
                  (unsigned long long)Arena->Iova,
                  (unsigned long long)Arena->Length);
        RtlZeroMemory(Arena, sizeof(*Arena));
        return;
    }
    if (Arena->BaseVirtual != NULL)
        MmFreeContiguousMemory(Arena->BaseVirtual);
    RtlZeroMemory(Arena, sizeof(*Arena));
}

BOOLEAN
AppleBcmDartArenaAlloc(PAPPLE_BCM_DART_ARENA Arena, SIZE_T Length,
                       SIZE_T Alignment, PVOID *Virtual, uint64_t *Iova)
{
    SIZE_T aligned;

    if (Virtual != NULL)
        *Virtual = NULL;
    if (Iova != NULL)
        *Iova = 0;
    if (!Arena->Mapped || Length == 0 || Alignment == 0 ||
        (Alignment & (Alignment - 1)) != 0)
        return FALSE;

    aligned = (Arena->Offset + Alignment - 1) & ~(Alignment - 1);
    /* Overflow-safe capacity check. */
    if (aligned > (SIZE_T)Arena->Length ||
        Length > (SIZE_T)Arena->Length - aligned)
        return FALSE;

    if (Virtual != NULL)
        *Virtual = Arena->AlignedVirtual + aligned;
    if (Iova != NULL)
        *Iova = Arena->Iova + aligned;
    Arena->Offset = aligned + Length;
    return TRUE;
}

VOID
AppleBcmDartArenaReset(PAPPLE_BCM_DART_ARENA Arena)
{
    Arena->Offset = 0;
    if (Arena->Mapped && Arena->AlignedVirtual != NULL)
        RtlZeroMemory(Arena->AlignedVirtual, (SIZE_T)Arena->Length);
}

VOID
AppleBcmDartClientClose(PAPPLE_BCM_DART_CLIENT Client, PCSTR LogPrefix)
{
    if (Client->BypassMode) {
        Client->Acquired = FALSE;
        Client->Token = 0;
        Client->TargetOpen = FALSE;
        Client->BypassMode = FALSE;
        return;
    }
    if (Client->Acquired) {
        struct ntasi_dart_client_request request;
        struct ntasi_dart_client_reply reply;
        NTSTATUS status;

        ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_RELEASE);
        request.token = Client->Token;
        status = AppleBcmDartSend(Client, &request, &reply, LogPrefix);
        /*
         * Only a received reply saying OK proves the provider retracted
         * every PTE this client still held. Record that separately from
         * Acquired (which is cleared either way): ArenaDestroy's free
         * decision consults ReleaseConfirmed for the Destroy-after-Close
         * order, and leaks rather than frees when retraction was never
         * confirmed. See the ordering contract in AppleBcmDartClient.h.
         */
        Client->ReleaseConfirmed =
            NT_SUCCESS(status) && reply.core_status == NTASI_DART_CLIENT_OK;
        if (!Client->ReleaseConfirmed) {
            DARTC_LOG(LogPrefix, DPFLTR_ERROR_LEVEL,
                      "release was not confirmed (0x%08lx, core=%d %s); any "
                      "arena destroyed after this close will be LEAKED "
                      "rather than freed\n",
                      status, reply.core_status,
                      ntasi_dart_client_status_text(reply.core_status));
        }
        Client->Acquired = FALSE;
        Client->Token = 0;
    }
    if (Client->NotificationHandle != NULL) {
        IoUnregisterPlugPlayNotificationEx(Client->NotificationHandle);
        Client->NotificationHandle = NULL;
    }
    if (Client->Target != NULL) {
        if (Client->TargetOpen)
            WdfIoTargetClose(Client->Target);
        WdfObjectDelete(Client->Target);
        Client->Target = NULL;
        Client->TargetOpen = FALSE;
    }
}
