/* SPDX-License-Identifier: MIT
 *
 * AppleSdHost -- an sdport.sys miniport for the Genesys Logic GL9755 on the
 * J414s (MacBook Pro 14" M2 Pro, Apple T6020).
 *
 * WHY A MINIPORT AND NOT A FILTER OVER sdbus.sys
 * ==============================================
 *
 * The inbox stack binds this device by class code (PCI\CC_080501 -> sdbus.sys)
 * and cannot drive it.  Two independent reasons, each sufficient on its own,
 * and neither fixable from outside sdbus:
 *
 *   1. SUB-WORD READS.  The GL9755 answers 16- and 8-bit reads of its BAR with
 *      all-ones.  sdbus polls SOFTWARE_RESET (0x2F) as a byte and
 *      CLOCK_CONTROL (0x2C) as a halfword, so the reset bits never appear to
 *      clear and its 100-iteration loop exhausts into STATUS_DEVICE_NOT_READY.
 *      That is the measured 0xC00000A3 on this devnode.
 *
 *      sdbus already contains the fix.  Its byte reader (.text+0x3050) and
 *      halfword reader (.text+0x3158) both branch on bit 22 of the host flags
 *      word at devext+0x20 into `and reg,#0xfffc` / 32-bit `ldr` / `lsr` /
 *      `uxtb|uxth` -- the identical arithmetic to Linux's sdhci_gli_readb and
 *      sdhci_gli_readw.  Its halfword writer (.text+0x31d0) branches into a
 *      dword read-modify-write with a per-dword write-1-to-clear mask table at
 *      0x140037500.  Bit 22 is set at exactly two sites, VA 0x14001f27c and
 *      0x14001f2ac, reached when the `CompatType` value on the devnode reads 5
 *      or 4 respectively.
 *
 *      It is unreachable for us.  That whole quirk block sits behind a memcmp
 *      at VA 0x14001f1c8 requiring
 *      IoGetDeviceProperty(DevicePropertyBusTypeGuid) == GUID_BUS_TYPE_ACPI
 *      (the constant at 0x140035080).  Our reader is PCI-enumerated, so its
 *      bus-type GUID is GUID_BUS_TYPE_PCI (0x140035060) and the CompatType
 *      dispatch is never executed.  There is no registry value, INF directive
 *      or filter that can turn bit 22 on for a PCI devnode.
 *
 *   2. MSI NEVER DELIVERS ON THIS PLATFORM.  sdbus is interrupt-driven with no
 *      polled completion path for this bus type, so even a corrected read path
 *      would leave every command waiting on an interrupt that never arrives.
 *
 * So the device needs its own function driver.  sdport.sys is the cheapest
 * correct shape for one: it is present in the target image, it imports only
 * ntoskrnl and HAL (verified -- it is NOT a KMDF client, so this miniport
 * needs no WDF binding), it supports PCI-enumerated controllers natively
 * (SDPORT_BUS_TYPE has SdBusTypePci and SDPORT_PCI_CONFIG_INFO carries the
 * IDs), and it leaves ONE HUNDRED PERCENT of register access to the miniport.
 * That is precisely where both defects live, so this is the smallest surface
 * on which both can be fixed at once.  sdport keeps the SD protocol, the child
 * PDO enumeration that inbox sdstor.sys binds, power management and crashdump.
 *
 * HOW IT MOVES DATA
 * =================
 *
 * The GL9755 is requester ID 0x200 behind dart-apcie1, a separate IOMMU from
 * Wi-Fi/BT, and SDPORT's scatter/gather addresses are not mapped into it.  So
 * the driver puts that one stream into full bypass at slot init, after a
 * read-only probe proves the stream is one it may take over and with PCI bus
 * mastering held clear across the transition.  With bypass in place the
 * physical addresses in SDPORT's scatter/gather list are exactly what the
 * controller must emit, and ADMA2 moves the payload with no CPU copy.
 *
 * If any part of that fails the driver stays on PIO through the data port,
 * which is correct but is the thing that caps throughput: every 512-byte block
 * is a CPU loop over one FIFO register plus a DPC round trip.
 *
 * High Speed is likewise not an SDHCI clock divider on this part -- 50 MHz is
 * a vendor PLL behind a write-protect bit in PCI config space.  It is
 * programmed once at slot init and advertised only if it reads back.
 *
 * WHAT THIS DRIVER DELIBERATELY DOES NOT DO YET
 * ==============================================
 *
 *   - No UHS-I, no tuning, no 1.8V signalling switch.  The card runs at 3.3V;
 *     the GL9755's separate internal 1.8V rail follows its required staged
 *     power-up sequence.
 *   - No 8-bit bus width; this is an SD slot, not eMMC.
 *
 * Each of those is a smaller driver on purpose.  None of them is on the path
 * to answering the question this driver exists to answer.
 */

#include "AppleSdHost.h"

#include <initguid.h>
#include <wdmguid.h>

NTKERNELAPI
PDEVICE_OBJECT
IoGetDeviceAttachmentBaseRef(
    _In_ PDEVICE_OBJECT DeviceObject
    );

#define SDHOST_LOG(level, ...) \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (level), "AppleSdHost: " __VA_ARGS__))

#define APPLE_SDHOST_PCI_CONFIG_LENGTH 256u
#define APPLE_SDHOST_PCI_CAPABILITIES_POINTER 0x34u
#define APPLE_SDHOST_PCI_CAPABILITY_PM 0x01u
#define APPLE_SDHOST_PCI_PM_CONTROL 0x04u
#define APPLE_SDHOST_PCI_PM_STATE_MASK 0x0003u
#define APPLE_SDHOST_PCI_PM_D3HOT 0x0003u
#define APPLE_SDHOST_PCI_PM_NO_SOFT_RESET 0x0008u
#define APPLE_SDHOST_PCI_PM_PME_STATUS 0x8000u

typedef struct _APPLE_SDHOST_PCI_PM_RESULT {
    ULONG CapabilityOffset;
    ULONG ControlBefore;
    ULONG ControlAfter;
    ULONG Status;
} APPLE_SDHOST_PCI_PM_RESULT;

static APPLE_SDHOST_PCI_PM_RESULT AppleSdHostPciPmResult;

typedef struct _APPLE_SDHOST_DART_PROBE_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_SDHOST_DART_PROBE_CONTEXT, *PAPPLE_SDHOST_DART_PROBE_CONTEXT;

static int AppleSdHostDartRead32(void *Context, uint32_t Offset,
                                 uint32_t *Value)
{
    PAPPLE_SDHOST_DART_PROBE_CONTEXT context =
        (PAPPLE_SDHOST_DART_PROBE_CONTEXT)Context;

    if (context == NULL || Value == NULL || context->Base == NULL ||
        context->Length < sizeof(ULONG) || (Offset & 3u) != 0u ||
        Offset > context->Length - sizeof(ULONG)) {
        return -1;
    }
    *Value = READ_REGISTER_ULONG((volatile ULONG *)(context->Base + Offset));
    return 0;
}

static int AppleSdHostDartWrite32(void *Context, uint32_t Offset,
                                  uint32_t Value)
{
    PAPPLE_SDHOST_DART_PROBE_CONTEXT context =
        (PAPPLE_SDHOST_DART_PROBE_CONTEXT)Context;

    if (context == NULL || context->Base == NULL ||
        context->Length < sizeof(ULONG) || (Offset & 3u) != 0u ||
        Offset > context->Length - sizeof(ULONG)) {
        return -1;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(context->Base + Offset), Value);
    return 0;
}

static int AppleSdHostDartBarrier(void *Context)
{
    UNREFERENCED_PARAMETER(Context);

    /* READ/WRITE_REGISTER_* already carry the device-memory ordering this
     * needs on ARM64; the explicit barrier is what makes the core's ordering
     * requirement visible rather than assumed. */
    KeMemoryBarrier();
    return 0;
}

/* Clear or restore PCI Bus Master.  The DART stream underneath this device
 * must not be transitioned while the endpoint can still issue DMA, and the
 * core refuses to write anything unless the caller proves it is clear. */
static NTSTATUS AppleSdHostSetBusMaster(PSD_MINIPORT Miniport, BOOLEAN Enable,
                                        PUSHORT Previous)
{
    USHORT command = 0;
    USHORT updated;
    NTSTATUS status;

    status = SdPortGetPciConfigSpace(Miniport, APPLE_SDHOST_PCI_COMMAND,
                                     (PUCHAR)&command, sizeof(command));
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (Previous != NULL) {
        *Previous = command;
    }

    updated = Enable
                  ? (USHORT)(command | APPLE_SDHOST_PCI_COMMAND_BUS_MASTER)
                  : (USHORT)(command & ~APPLE_SDHOST_PCI_COMMAND_BUS_MASTER);
    if (updated == command) {
        return STATUS_SUCCESS;
    }

    status = SdPortSetPciConfigSpace(Miniport, APPLE_SDHOST_PCI_COMMAND,
                                     (PUCHAR)&updated, sizeof(updated));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Prove it, rather than assuming the write landed.  A bus master that is
     * still enabled here would let the endpoint DMA through a stream that is
     * about to be reprogrammed. */
    status = SdPortGetPciConfigSpace(Miniport, APPLE_SDHOST_PCI_COMMAND,
                                     (PUCHAR)&command, sizeof(command));
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (((command & APPLE_SDHOST_PCI_COMMAND_BUS_MASTER) != 0u) != (Enable != FALSE)) {
        return STATUS_DEVICE_NOT_READY;
    }
    return STATUS_SUCCESS;
}

/*
 * Put this device's dart-apcie1 stream into full bypass so the controller's
 * ADMA2 addresses reach memory untranslated, which is what makes SDPORT's
 * scatter/gather physical addresses usable without any IOVA mapping of our
 * own.  Fail-closed at every step: the core leaves the stream disabled with
 * TCR and TTBR cleared if it cannot prove the transition, and DMA stays
 * unadvertised unless this returns success.
 */
static VOID AppleSdHostEnableDartBypass(PAPPLE_SDHOST_SLOT Slot,
                                        PSD_MINIPORT Miniport)
{
    APPLE_SDHOST_DART_PROBE_CONTEXT context;
    struct ntasi_sd_dart_io io;
    PHYSICAL_ADDRESS physical;
    USHORT previousCommand = 0;
    NTSTATUS status;

    Slot->DartBypassStatus = NTASI_SD_DART_ERR_IO;
    Slot->DartBypassEnabled = FALSE;
    RtlZeroMemory(&Slot->DartDomain, sizeof(Slot->DartDomain));

    if (Slot->CrashdumpMode || Miniport == NULL) {
        Slot->DartBypassStatus = NTASI_SD_DART_ERR_UNSUPPORTED;
        return;
    }

    if (Slot->DartForcePio) {
        Slot->DartBypassStatus = NTASI_SD_DART_ERR_UNSUPPORTED;
        return;
    }

    if (Slot->DartCarrierManaged) {
        /* EL2 carrier owns dart-apcie2 with a guest-RAM-confined Gen3 DART
         * identity map; never touch legacy 0x595000000 DART MMIO. */
        Slot->DartBypassStatus = NTASI_SD_DART_OK;
        Slot->DartBypassEnabled = TRUE;
        return;
    }

    /* The read-only probe has to have succeeded and reported a stream this
     * driver is allowed to take over.  An inherited live translation is not
     * ours to overwrite. */
    if (Slot->DartProbeStatus != NTASI_SD_DART_OK) {
        Slot->DartBypassStatus = Slot->DartProbeStatus;
        return;
    }
    if ((Slot->DartSnapshot.params4 & NTASI_SD_DART_PARAMS4_FULL_BYPASS) == 0u) {
        Slot->DartBypassStatus = NTASI_SD_DART_ERR_UNSUPPORTED;
        return;
    }

    status = AppleSdHostSetBusMaster(Miniport, FALSE, &previousCommand);
    if (!NT_SUCCESS(status)) {
        Slot->DartBypassStatus = NTASI_SD_DART_ERR_BUS_MASTER_ACTIVE;
        return;
    }

    physical.QuadPart = (LONGLONG)APPLE_SDHOST_DART_PHYSICAL_BASE;
    context.Base = (PUCHAR)MmMapIoSpaceEx(
        physical, APPLE_SDHOST_DART_REGISTER_LENGTH,
        PAGE_READWRITE | PAGE_NOCACHE);
    context.Length = context.Base != NULL
                         ? APPLE_SDHOST_DART_REGISTER_LENGTH
                         : 0u;
    if (context.Base == NULL) {
        (VOID)AppleSdHostSetBusMaster(Miniport, TRUE, NULL);
        Slot->DartBypassStatus = NTASI_SD_DART_ERR_IO;
        return;
    }

    RtlZeroMemory(&io, sizeof(io));
    io.context = &context;
    io.read32 = AppleSdHostDartRead32;
    io.write32 = AppleSdHostDartWrite32;
    io.barrier = AppleSdHostDartBarrier;

    Slot->DartBypassStatus = (LONG)ntasi_sd_dart_enable_bypass(
        &Slot->DartDomain, &io, 1, APPLE_SDHOST_DART_SID,
        APPLE_SDHOST_DART_POLL_ATTEMPTS);

    MmUnmapIoSpace(context.Base, context.Length);
    context.Base = NULL;
    context.Length = 0u;

    if (Slot->DartBypassStatus == NTASI_SD_DART_OK &&
        Slot->DartDomain.bypass_enabled != 0) {
        Slot->DartBypassEnabled = TRUE;
    }

    /* Bus mastering comes back on only after the stream is settled -- and it
     * comes back on even when the transition failed, because leaving the
     * endpoint half-configured is worse than leaving it as we found it. */
    if ((previousCommand & APPLE_SDHOST_PCI_COMMAND_BUS_MASTER) != 0u) {
        (VOID)AppleSdHostSetBusMaster(Miniport, TRUE, NULL);
    }
}

/* Undo the bypass before the endpoint goes away, proving TCR and TTBR are
 * clear.  A stream left in bypass after this driver unloads would let any
 * later owner of the device DMA anywhere in memory. */
static VOID AppleSdHostDisableDartBypass(PAPPLE_SDHOST_SLOT Slot,
                                         PSD_MINIPORT Miniport)
{
    APPLE_SDHOST_DART_PROBE_CONTEXT context;
    struct ntasi_sd_dart_io io;
    PHYSICAL_ADDRESS physical;
    USHORT previousCommand = 0;

    if (!Slot->DartBypassEnabled || Slot->CrashdumpMode || Miniport == NULL) {
        return;
    }
    if (Slot->DartCarrierManaged) {
        Slot->DartBypassEnabled = FALSE;
        Slot->DmaEnabled = FALSE;
        return;
    }
    if (!NT_SUCCESS(AppleSdHostSetBusMaster(Miniport, FALSE, &previousCommand))) {
        return;
    }

    physical.QuadPart = (LONGLONG)APPLE_SDHOST_DART_PHYSICAL_BASE;
    context.Base = (PUCHAR)MmMapIoSpaceEx(
        physical, APPLE_SDHOST_DART_REGISTER_LENGTH,
        PAGE_READWRITE | PAGE_NOCACHE);
    context.Length = context.Base != NULL
                         ? APPLE_SDHOST_DART_REGISTER_LENGTH
                         : 0u;
    if (context.Base == NULL) {
        return;
    }

    RtlZeroMemory(&io, sizeof(io));
    io.context = &context;
    io.read32 = AppleSdHostDartRead32;
    io.write32 = AppleSdHostDartWrite32;
    io.barrier = AppleSdHostDartBarrier;

    Slot->DartBypassStatus = (LONG)ntasi_sd_dart_disable(
        &Slot->DartDomain, &io, 1, APPLE_SDHOST_DART_SID,
        APPLE_SDHOST_DART_POLL_ATTEMPTS);
    Slot->DartBypassEnabled = FALSE;
    Slot->DmaEnabled = FALSE;

    MmUnmapIoSpace(context.Base, context.Length);

    /* Leave the endpoint as it was found.  Cleanup is also the path a PnP
     * stop/start cycle takes, and a device restarted with bus mastering still
     * disabled would never DMA again. */
    if ((previousCommand & APPLE_SDHOST_PCI_COMMAND_BUS_MASTER) != 0u) {
        (VOID)AppleSdHostSetBusMaster(Miniport, TRUE, NULL);
    }
}

static NTSTATUS AppleSdHostReadDword(PCWSTR KeyPath, PCWSTR ValueName,
                                     PULONG Value);

static NTSTATUS AppleSdHostQueryInterfaceCompletion(
    PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static VOID AppleSdHostAcquirePciBusInterface(PAPPLE_SDHOST_SLOT Slot)
{
    PDEVICE_OBJECT fdo;
    PDEVICE_OBJECT pdo;
    KEVENT event;
    PIRP irp;
    PIO_STACK_LOCATION stack;
    NTSTATUS status;

    Slot->PciBusInterfaceValid = FALSE;
    RtlZeroMemory(&Slot->PciBusInterface, sizeof(Slot->PciBusInterface));

    if (Slot->CrashdumpMode || Slot->Miniport == NULL ||
        Slot->Miniport->ConfigurationInfo.DeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    fdo = (PDEVICE_OBJECT)Slot->Miniport->ConfigurationInfo.DeviceObject;
    pdo = IoGetDeviceAttachmentBaseRef(fdo);
    if (pdo == NULL) {
        return;
    }

    irp = IoAllocateIrp(pdo->StackSize, FALSE);
    if (irp == NULL) {
        ObDereferenceObject(pdo);
        return;
    }

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    irp->IoStatus.Information = 0;
    stack = IoGetNextIrpStackLocation(irp);
    stack->MajorFunction = IRP_MJ_PNP;
    stack->MinorFunction = IRP_MN_QUERY_INTERFACE;
    stack->Parameters.QueryInterface.InterfaceType =
        &GUID_BUS_INTERFACE_STANDARD;
    stack->Parameters.QueryInterface.Size = sizeof(BUS_INTERFACE_STANDARD);
    stack->Parameters.QueryInterface.Version = 1;
    stack->Parameters.QueryInterface.Interface =
        (PINTERFACE)&Slot->PciBusInterface;
    stack->Parameters.QueryInterface.InterfaceSpecificData = NULL;

    IoSetCompletionRoutine(irp, AppleSdHostQueryInterfaceCompletion, &event,
                           TRUE, TRUE, TRUE);
    status = IoCallDriver(pdo, irp);
    if (status == STATUS_PENDING) {
        (VOID)KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
    }
    status = irp->IoStatus.Status;

    IoFreeIrp(irp);
    ObDereferenceObject(pdo);

    if (NT_SUCCESS(status) && Slot->PciBusInterface.GetBusData != NULL &&
        Slot->PciBusInterface.SetBusData != NULL) {
        Slot->PciBusInterfaceValid = TRUE;
    } else {
        RtlZeroMemory(&Slot->PciBusInterface, sizeof(Slot->PciBusInterface));
    }
}

static VOID AppleSdHostReleasePciBusInterface(PAPPLE_SDHOST_SLOT Slot)
{
    if (Slot->PciBusInterfaceValid) {
        if (Slot->PciBusInterface.InterfaceDereference != NULL) {
            Slot->PciBusInterface.InterfaceDereference(
                Slot->PciBusInterface.Context);
        }
        RtlZeroMemory(&Slot->PciBusInterface, sizeof(Slot->PciBusInterface));
        Slot->PciBusInterfaceValid = FALSE;
    }
}

static NTSTATUS AppleSdHostGliReadDword(PAPPLE_SDHOST_SLOT Slot, ULONG Offset,
                                        uint32_t *Value)
{
    ULONG bytes;

    if (Slot == NULL || Value == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Slot->PciBusInterfaceValid) {
        bytes = Slot->PciBusInterface.GetBusData(
            Slot->PciBusInterface.Context, PCI_WHICHSPACE_CONFIG, Value,
            Offset, sizeof(*Value));
        return bytes == sizeof(*Value) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
    }
    if (Offset <= 0xFCu && Slot->Miniport != NULL) {
        return SdPortGetPciConfigSpace(Slot->Miniport, (UCHAR)Offset,
                                       (PUCHAR)Value, sizeof(*Value));
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS AppleSdHostGliWriteDword(PAPPLE_SDHOST_SLOT Slot, ULONG Offset,
                                         uint32_t Value)
{
    ULONG bytes;

    if (Slot == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Slot->PciBusInterfaceValid) {
        bytes = Slot->PciBusInterface.SetBusData(
            Slot->PciBusInterface.Context, PCI_WHICHSPACE_CONFIG, &Value,
            Offset, sizeof(Value));
        return bytes == sizeof(Value) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
    }
    if (Offset <= 0xFCu && Slot->Miniport != NULL) {
        return SdPortSetPciConfigSpace(Slot->Miniport, (UCHAR)Offset,
                                       (PUCHAR)&Value, sizeof(Value));
    }
    return STATUS_NOT_SUPPORTED;
}

/*
 * Program the GL9755 vendor configuration registers behind the extended-config
 * write-protect unlock at offset 0x800: Apple Silicon MacBooks wire inverted
 * card-detect and write-protect pins (PECONF 0x44 bits 30..31), and Linux's
 * gl9755_hw_setting clears LFCLK/DMACLK in PECONF and SCP_DIS in SerDes (0x70).
 *
 * Fail-closed: WT (0x800) is always re-locked on every exit path.
 */
static VOID AppleSdHostInitGliVendor(PAPPLE_SDHOST_SLOT Slot)
{
    struct ntasi_gli9755_vendor_snapshot snapshot;
    struct ntasi_gli9755_vendor_plan plan;
    uint32_t peconfReadback = 0;
    uint32_t serdesReadback = 0;
    ULONG invertCd = 1u;
    ULONG invertWp = 1u;
    int planned;

    Slot->GliVendorStatus = NTASI_GLI9755_PLL_ERR_ARGUMENT;
    Slot->GliWtValue = 0u;
    Slot->GliPeconfBefore = 0u;
    Slot->GliPeconfAfter = 0u;
    Slot->GliSerdesAfter = 0u;

    if (Slot->CrashdumpMode || !Slot->PciBusInterfaceValid) {
        return;
    }

    if (!Slot->GliInvertCached && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        (VOID)AppleSdHostReadDword(APPLE_SDHOST_PARAMETERS_KEY,
                                   L"NtasiSdHostInvertCd", &invertCd);
        (VOID)AppleSdHostReadDword(APPLE_SDHOST_PARAMETERS_KEY,
                                   L"NtasiSdHostInvertWp", &invertWp);
        Slot->GliInvertCd = invertCd;
        Slot->GliInvertWp = invertWp;
        Slot->GliInvertCached = TRUE;
    } else if (Slot->GliInvertCached) {
        invertCd = Slot->GliInvertCd;
        invertWp = Slot->GliInvertWp;
    }

    RtlZeroMemory(&snapshot, sizeof(snapshot));
    if (!NT_SUCCESS(AppleSdHostGliReadDword(Slot,
                                            APPLE_SDHOST_GLI_WRITE_PROTECT,
                                            &snapshot.write_protect)) ||
        !NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_PECONF,
                                            &snapshot.peconf)) ||
        !NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_SERDES,
                                            &snapshot.serdes))) {
        return;
    }

    Slot->GliWtValue = snapshot.write_protect;
    Slot->GliPeconfBefore = snapshot.peconf;

    planned = ntasi_gli9755_plan_vendor_init(&plan, &snapshot,
                                             invertCd != 0u ? 1u : 0u,
                                             invertWp != 0u ? 1u : 0u);
    if (planned != NTASI_GLI9755_PLL_OK) {
        Slot->GliVendorStatus = planned;
        return;
    }

    if (!NT_SUCCESS(AppleSdHostGliWriteDword(Slot,
                                             APPLE_SDHOST_GLI_WRITE_PROTECT,
                                             plan.write_protect_unlocked))) {
        return;
    }

    /* From here every exit re-locks the write protect at 0x800. */
    if (NT_SUCCESS(AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_PECONF,
                                            plan.peconf_final)) &&
        NT_SUCCESS(AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_SERDES,
                                            plan.serdes_final)) &&
        NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_PECONF,
                                           &peconfReadback)) &&
        NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_SERDES,
                                           &serdesReadback))) {
        Slot->GliPeconfAfter = peconfReadback;
        Slot->GliSerdesAfter = serdesReadback;
        if (peconfReadback == plan.peconf_final &&
            serdesReadback == plan.serdes_final) {
            Slot->GliVendorStatus = NTASI_GLI9755_PLL_OK;
        } else {
            Slot->GliVendorStatus = NTASI_GLI9755_PLL_ERR_FREQUENCY;
        }
    }

    (VOID)AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_WRITE_PROTECT,
                                   plan.write_protect_locked);
}

static NTSTATUS AppleSdHostSetVendorPll(PAPPLE_SDHOST_SLOT Slot,
                                        ULONG FrequencyKhz)
{
    struct ntasi_gli9755_pll_snapshot snapshot;
    struct ntasi_gli9755_pll_plan plan;
    uint32_t readback = 0;
    NTSTATUS status = STATUS_IO_DEVICE_ERROR;
    int planned;

    if (Slot == NULL || Slot->CrashdumpMode || !Slot->PciBusInterfaceValid) {
        return STATUS_NOT_SUPPORTED;
    }

    RtlZeroMemory(&snapshot, sizeof(snapshot));
    if (!NT_SUCCESS(AppleSdHostGliReadDword(Slot,
                                            APPLE_SDHOST_GLI_WRITE_PROTECT,
                                            &snapshot.write_protect)) ||
        !NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_PLL,
                                            &snapshot.pll)) ||
        !NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_PLLSSC,
                                            &snapshot.pllssc)) ||
        !NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_MISC,
                                            &snapshot.misc))) {
        return STATUS_IO_DEVICE_ERROR;
    }

    planned = ntasi_gli9755_plan_clock(&plan, &snapshot, FrequencyKhz);
    if (planned != NTASI_GLI9755_PLL_OK) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!NT_SUCCESS(AppleSdHostGliWriteDword(Slot,
                                             APPLE_SDHOST_GLI_WRITE_PROTECT,
                                             plan.write_protect_unlocked))) {
        return STATUS_IO_DEVICE_ERROR;
    }

    if (plan.program_frequency == 0u) {
        if (NT_SUCCESS(AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_PLL,
                                                plan.pll_disabled)) &&
            NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_PLL,
                                               &readback)) &&
            readback == plan.pll_final) {
            status = STATUS_SUCCESS;
        }
    } else if (NT_SUCCESS(AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_PLL,
                                                   plan.pll_disabled)) &&
               NT_SUCCESS(AppleSdHostGliWriteDword(Slot,
                                                   APPLE_SDHOST_GLI_PLLSSC,
                                                   plan.pllssc_programmed)) &&
               NT_SUCCESS(AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_PLL,
                                                   plan.pll_ssc_programmed)) &&
               NT_SUCCESS(AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_PLL,
                                                   plan.pll_final))) {
        SdPortWait(APPLE_SDHOST_GLI_PLL_SETTLE_US);
        if (NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_PLL,
                                               &readback)) &&
            readback == plan.pll_final) {
            status = STATUS_SUCCESS;
        }
    }

    (VOID)AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_WRITE_PROTECT,
                                   plan.write_protect_locked);
    return status;
}

/*
 * The GL9755's 50 MHz High Speed mode is not the SDHCI clock divider: it is a
 * vendor PLL behind a write-protect bit in PCIe extended config space (0x800).
 * The exact LDIV/PDIV/SSC transition is derived by the portable core from the
 * same constants Linux's sdhci-pci-gli uses; this performs it and proves it.
 *
 * Fail-closed: the write protect is re-locked on every path, and High Speed is
 * not advertised unless the final PLL word reads back as programmed.
 */
static VOID AppleSdHostProgramHighSpeedPll(PAPPLE_SDHOST_SLOT Slot,
                                           PSD_MINIPORT Miniport)
{
    struct ntasi_gli9755_pll_snapshot snapshot;
    struct ntasi_gli9755_pll_plan plan;
    uint32_t readback = 0;
    int planned;

    Slot->HighSpeedPllStatus = NTASI_GLI9755_PLL_ERR_ARGUMENT;
    Slot->HighSpeedPllActualKhz = 0u;
    Slot->HighSpeedEnabled = FALSE;

    if (Slot->CrashdumpMode || Miniport == NULL || !Slot->PciBusInterfaceValid) {
        return;
    }

    RtlZeroMemory(&snapshot, sizeof(snapshot));
    if (!NT_SUCCESS(AppleSdHostGliReadDword(Slot,
                                            APPLE_SDHOST_GLI_WRITE_PROTECT,
                                            &snapshot.write_protect)) ||
        !NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_PLL,
                                            &snapshot.pll)) ||
        !NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_PLLSSC,
                                            &snapshot.pllssc)) ||
        !NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_MISC,
                                            &snapshot.misc))) {
        Slot->HighSpeedPllStatus = NTASI_GLI9755_PLL_ERR_ARGUMENT;
        return;
    }

    planned = ntasi_gli9755_plan_clock(&plan, &snapshot,
                                       APPLE_SDHOST_HIGH_SPEED_KHZ);
    if (planned != NTASI_GLI9755_PLL_OK || plan.program_frequency == 0u) {
        Slot->HighSpeedPllStatus = planned != NTASI_GLI9755_PLL_OK
                                       ? planned
                                       : NTASI_GLI9755_PLL_ERR_FREQUENCY;
        return;
    }

    if (!NT_SUCCESS(AppleSdHostGliWriteDword(Slot,
                                             APPLE_SDHOST_GLI_WRITE_PROTECT,
                                             plan.write_protect_unlocked))) {
        Slot->HighSpeedPllStatus = NTASI_GLI9755_PLL_ERR_ARGUMENT;
        return;
    }

    /* From here every exit re-locks the write protect. */
    if (NT_SUCCESS(AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_PLL,
                                            plan.pll_disabled)) &&
        NT_SUCCESS(AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_PLLSSC,
                                            plan.pllssc_programmed)) &&
        NT_SUCCESS(AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_PLL,
                                            plan.pll_ssc_programmed)) &&
        NT_SUCCESS(AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_PLL,
                                            plan.pll_final))) {
        /* The PLL needs its settle interval before anything reads it back. */
        SdPortWait(APPLE_SDHOST_GLI_PLL_SETTLE_US);
        if (NT_SUCCESS(AppleSdHostGliReadDword(Slot, APPLE_SDHOST_GLI_PLL,
                                               &readback)) &&
            readback == plan.pll_final) {
            Slot->HighSpeedPllStatus = NTASI_GLI9755_PLL_OK;
            Slot->HighSpeedPllActualKhz = plan.actual_khz;
            Slot->HighSpeedEnabled = TRUE;
        } else {
            Slot->HighSpeedPllStatus = NTASI_GLI9755_PLL_ERR_FREQUENCY;
        }
    }

    (VOID)AppleSdHostGliWriteDword(Slot, APPLE_SDHOST_GLI_WRITE_PROTECT,
                                   plan.write_protect_locked);

    if (Slot->HighSpeedEnabled) {
        /* Leave the vendor 50 MHz PLL disabled until SdSetClock requests
         * High Speed, so 400 kHz discovery and 25 MHz Default Speed use the
         * ordinary SDHCI clock divider. */
        (VOID)AppleSdHostSetVendorPll(Slot, 0u);
    }
}

static BOOLEAN AppleSdHostQueryCarrierSdxcIdentityDart(VOID)
{
#if defined(_M_ARM64) && defined(__clang__)
    /* Query Aura EL2 J8MEDCAP ("J8MEDCAP" -> "J8MEDOK\0", bit 3 = SDXC). */
    register ULONGLONG x0 __asm__("x0") = 0x4A384D4544434150ULL;
    register ULONGLONG x1 __asm__("x1") = 0ULL;
    __asm__ __volatile__("hvc #0" : "+r"(x0), "+r"(x1) : : "x2", "x3", "memory");
    return (x0 == 0x4A384D45444F4BULL && ((x1 & (1ULL << 3)) != 0ULL))
               ? TRUE
               : FALSE;
#else
    return FALSE;
#endif
}

static VOID AppleSdHostProbeDart(PAPPLE_SDHOST_SLOT Slot)
{
    APPLE_SDHOST_DART_PROBE_CONTEXT context;
    struct ntasi_sd_dart_io io;
    PHYSICAL_ADDRESS physical;
    ULONG dartMode = 0u;

    RtlZeroMemory(&Slot->DartSnapshot, sizeof(Slot->DartSnapshot));
    Slot->DartProbeStatus = NTASI_SD_DART_ERR_IO;
    Slot->DartCarrierManaged = FALSE;
    Slot->DartForcePio = FALSE;
    if (Slot->CrashdumpMode) {
        return;
    }

    if (NT_SUCCESS(AppleSdHostReadDword(APPLE_SDHOST_PARAMETERS_KEY,
                                        L"NtasiSdHostDartMode", &dartMode))) {
        if (dartMode == 1u) {
            Slot->DartCarrierManaged = TRUE;
            Slot->DartProbeStatus = NTASI_SD_DART_OK;
            return;
        }
        if (dartMode == 2u) {
            Slot->DartForcePio = TRUE;
            Slot->DartProbeStatus = NTASI_SD_DART_ERR_UNSUPPORTED;
            return;
        }
    } else if (AppleSdHostQueryCarrierSdxcIdentityDart()) {
        Slot->DartCarrierManaged = TRUE;
        Slot->DartProbeStatus = NTASI_SD_DART_OK;
        return;
    }

    physical.QuadPart = (LONGLONG)APPLE_SDHOST_DART_PHYSICAL_BASE;
    context.Base = (PUCHAR)MmMapIoSpaceEx(
        physical, APPLE_SDHOST_DART_REGISTER_LENGTH,
        PAGE_READONLY | PAGE_NOCACHE);
    context.Length = context.Base != NULL
                         ? APPLE_SDHOST_DART_REGISTER_LENGTH
                         : 0u;
    if (context.Base == NULL) {
        return;
    }

    RtlZeroMemory(&io, sizeof(io));
    io.context = &context;
    io.read32 = AppleSdHostDartRead32;
    Slot->DartProbeStatus = (LONG)ntasi_sd_dart_probe(
        &Slot->DartSnapshot, &io, APPLE_SDHOST_DART_SID);

    MmUnmapIoSpace(context.Base, context.Length);
    context.Base = NULL;
    context.Length = 0u;
}

static USHORT AppleSdHostLoadUshort(const UCHAR *Bytes)
{
    USHORT value;

    RtlCopyMemory(&value, Bytes, sizeof(value));
    return value;
}

/* Linux's GL9755 probe deliberately toggles D3hot -> D0 after applying the
 * vendor settings. The transition is the only reset boundary that reaches
 * beyond SDHCI's register block, so repeat it before SDPORT maps the slot. */
static NTSTATUS AppleSdHostResetPciFunction(PSD_MINIPORT Miniport)
{
    UCHAR config[APPLE_SDHOST_PCI_CONFIG_LENGTH];
    UCHAR capability;
    ULONG visited = 0u;
    USHORT control;
    USHORT d3;
    USHORT d0;
    NTSTATUS status;

    RtlZeroMemory(&AppleSdHostPciPmResult, sizeof(AppleSdHostPciPmResult));
    status = SdPortGetPciConfigSpace(Miniport, 0u, config, sizeof(config));
    if (!NT_SUCCESS(status)) {
        AppleSdHostPciPmResult.Status = (ULONG)status;
        return status;
    }

    capability = (UCHAR)(config[APPLE_SDHOST_PCI_CAPABILITIES_POINTER] & ~3u);
    while (capability >= 0x40u && capability <= 0xF8u && visited++ < 48u) {
        if (config[capability] == APPLE_SDHOST_PCI_CAPABILITY_PM) {
            break;
        }
        capability = (UCHAR)(config[capability + 1u] & ~3u);
    }
    if (capability < 0x40u || capability > 0xF8u ||
        config[capability] != APPLE_SDHOST_PCI_CAPABILITY_PM) {
        AppleSdHostPciPmResult.Status = (ULONG)STATUS_NOT_SUPPORTED;
        return STATUS_NOT_SUPPORTED;
    }

    control = AppleSdHostLoadUshort(
        &config[capability + APPLE_SDHOST_PCI_PM_CONTROL]);
    AppleSdHostPciPmResult.CapabilityOffset = capability;
    AppleSdHostPciPmResult.ControlBefore = control;
    if ((control & (APPLE_SDHOST_PCI_PM_STATE_MASK |
                    APPLE_SDHOST_PCI_PM_NO_SOFT_RESET)) != 0u) {
        AppleSdHostPciPmResult.Status = (ULONG)STATUS_NOT_SUPPORTED;
        return STATUS_NOT_SUPPORTED;
    }

    /* PME_STATUS is write-one-to-clear. Preserve every ordinary control bit,
     * but never acknowledge a wake event as a side effect of this reset. */
    d3 = (USHORT)((control &
                   ~(APPLE_SDHOST_PCI_PM_STATE_MASK |
                     APPLE_SDHOST_PCI_PM_PME_STATUS)) |
                  APPLE_SDHOST_PCI_PM_D3HOT);
    status = SdPortSetPciConfigSpace(
        Miniport, (UCHAR)(capability + APPLE_SDHOST_PCI_PM_CONTROL),
        (PUCHAR)&d3, sizeof(d3));
    if (!NT_SUCCESS(status)) {
        AppleSdHostPciPmResult.Status = (ULONG)status;
        return status;
    }
    SdPortWait(10000u);

    d0 = (USHORT)(d3 & ~APPLE_SDHOST_PCI_PM_STATE_MASK);
    status = SdPortSetPciConfigSpace(
        Miniport, (UCHAR)(capability + APPLE_SDHOST_PCI_PM_CONTROL),
        (PUCHAR)&d0, sizeof(d0));
    if (!NT_SUCCESS(status)) {
        AppleSdHostPciPmResult.Status = (ULONG)status;
        return status;
    }
    SdPortWait(10000u);

    status = SdPortGetPciConfigSpace(
        Miniport, (UCHAR)(capability + APPLE_SDHOST_PCI_PM_CONTROL),
        (PUCHAR)&control, sizeof(control));
    AppleSdHostPciPmResult.ControlAfter = control;
    if (NT_SUCCESS(status) &&
        (control & APPLE_SDHOST_PCI_PM_STATE_MASK) != 0u) {
        status = STATUS_DEVICE_NOT_READY;
    }
    AppleSdHostPciPmResult.Status = (ULONG)status;
    return status;
}

/* ------------------------------------------------------------------------ */
/* Bus vtable -- the only place register access is expressed                  */
/* ------------------------------------------------------------------------ */

static uint32_t AppleSdHostRead32(void *Context, uint32_t Offset)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;

    if (slot->RegisterBase == NULL || Offset + 4u > slot->RegisterLength) {
        return 0xFFFFFFFFu;
    }

    return SdPortReadRegisterUlong(slot->RegisterBase, Offset);
}

static void AppleSdHostWrite32(void *Context, uint32_t Offset, uint32_t Value)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;

    if (slot->RegisterBase == NULL || Offset + 4u > slot->RegisterLength) {
        return;
    }

    SdPortWriteRegisterUlong(slot->RegisterBase, Offset, Value);
}

static void AppleSdHostWrite16(void *Context, uint32_t Offset, uint16_t Value)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;

    if (slot->RegisterBase == NULL || Offset + 2u > slot->RegisterLength) {
        return;
    }

    /* Sub-word WRITES are unaffected by the defect that breaks sub-word reads.
     * The measurement is in the README: an 8-bit write to 0x2E landed on the
     * right byte and disturbed neither neighbour. */
    SdPortWriteRegisterUshort(slot->RegisterBase, Offset, Value);
}

static void AppleSdHostWrite8(void *Context, uint32_t Offset, uint8_t Value)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;

    if (slot->RegisterBase == NULL || Offset + 1u > slot->RegisterLength) {
        return;
    }

    SdPortWriteRegisterUchar(slot->RegisterBase, Offset, Value);
}

static void AppleSdHostStall(void *Context, uint32_t Microseconds)
{
    UNREFERENCED_PARAMETER(Context);
    SdPortWait(Microseconds);
}

/* NOTE the shape of the struct being filled here: there is no read16 and no
 * read8 member to fill.  See AppleSdHostCore.h. */
static VOID AppleSdHostBindBus(PAPPLE_SDHOST_SLOT Slot)
{
    RtlZeroMemory(&Slot->Bus, sizeof(Slot->Bus));
    Slot->Bus.read32 = AppleSdHostRead32;
    Slot->Bus.write32 = AppleSdHostWrite32;
    Slot->Bus.write16 = AppleSdHostWrite16;
    Slot->Bus.write8 = AppleSdHostWrite8;
    Slot->Bus.stall = AppleSdHostStall;
    Slot->Bus.context = Slot;
}

/* ------------------------------------------------------------------------ */
/* Registry                                                                  */
/* ------------------------------------------------------------------------ */

static NTSTATUS AppleSdHostReadDword(PCWSTR KeyPath, PCWSTR ValueName, PULONG Value)
{
    UNICODE_STRING keyName;
    UNICODE_STRING valueName;
    OBJECT_ATTRIBUTES attributes;
    HANDLE key = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION information;
    ULONG length = 0;

    RtlInitUnicodeString(&keyName, KeyPath);
    InitializeObjectAttributes(&attributes, &keyName,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);

    status = ZwOpenKey(&key, KEY_READ, &attributes);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlInitUnicodeString(&valueName, ValueName);
    information = (PKEY_VALUE_PARTIAL_INFORMATION)buffer;
    status = ZwQueryValueKey(key, &valueName, KeyValuePartialInformation, information,
                             sizeof(buffer), &length);
    ZwClose(key);

    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (information->Type != REG_DWORD ||
        information->DataLength != sizeof(ULONG)) {
        return STATUS_OBJECT_TYPE_MISMATCH;
    }

    RtlCopyMemory(Value, information->Data, sizeof(ULONG));
    return STATUS_SUCCESS;
}

static ULONG AppleSdHostPollInterval(VOID)
{
    ULONG value = APPLE_SDHOST_POLL_MS_DEFAULT;

    if (!NT_SUCCESS(AppleSdHostReadDword(APPLE_SDHOST_PARAMETERS_KEY,
                                         L"NtasiSdHostPollIntervalMs", &value))) {
        return APPLE_SDHOST_POLL_MS_DEFAULT;
    }

    /* Clamp, and specifically refuse zero.  A zero here would disarm the only
     * completion path this device has. */
    if (value < APPLE_SDHOST_POLL_MS_MIN) {
        return APPLE_SDHOST_POLL_MS_MIN;
    }
    if (value > APPLE_SDHOST_POLL_MS_MAX) {
        return APPLE_SDHOST_POLL_MS_MAX;
    }

    return value;
}

/* ------------------------------------------------------------------------ */
/* Telemetry                                                                 */
/* ------------------------------------------------------------------------ */

static VOID AppleSdHostWriteTelemetryDword(HANDLE Key, PCWSTR Name, ULONG Value)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, Name);
    (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &Value, sizeof(Value));
}

static VOID AppleSdHostPublishTelemetry(PAPPLE_SDHOST_SLOT Slot)
{
    UNICODE_STRING keyName;
    UNICODE_STRING valueName;
    OBJECT_ATTRIBUTES attributes;
    HANDLE key = NULL;
    NTSTATUS status;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
        /* ZwSetValueKey is a passive-level API.  A DPC that wants telemetry
         * published has to leave it to the next passive-level caller rather
         * than publish from the wrong IRQL. */
        return;
    }

    RtlInitUnicodeString(&keyName, APPLE_SDHOST_SERVICE_KEY);
    InitializeObjectAttributes(&attributes, &keyName,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);

    status = ZwOpenKey(&key, KEY_SET_VALUE, &attributes);
    if (!NT_SUCCESS(status)) {
        return;
    }

    RtlInitUnicodeString(&valueName, L"AppleSdHostStartTelemetryV1");
    (VOID)ZwSetValueKey(key, &valueName, 0, REG_BINARY, &Slot->Telemetry,
                        sizeof(Slot->Telemetry));

    RtlInitUnicodeString(&valueName, L"NtasiSdHostCommandTrace");
    (VOID)ZwSetValueKey(key, &valueName, 0, REG_BINARY, Slot->CommandTrace,
                        sizeof(Slot->CommandTrace));

    /* The discrete values a capture script reads.  `NtasiSdHostSampled` is the
     * first one to look at: every other value below is meaningless unless its
     * bit is set there. */
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDriverRevision",
                                   Slot->Telemetry.driver_revision);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostSampled", Slot->Telemetry.sampled);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostWidthVerdict",
                                   Slot->Telemetry.width_verdict);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostWidthDword",
                                   Slot->Telemetry.width_dword);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostWidthHalf",
                                   Slot->Telemetry.width_half);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostWidthByte",
                                   Slot->Telemetry.width_byte);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostCapabilities",
                                   Slot->Telemetry.capabilities);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostCapabilities2",
                                   Slot->Telemetry.capabilities2);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostHostVersion",
                                   Slot->Telemetry.host_version);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPresentState",
                                   Slot->Telemetry.present_state);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostResetResult",
                                   Slot->Telemetry.reset_result);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostResetIterations",
                                   Slot->Telemetry.reset_iterations);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostClockResult",
                                   Slot->Telemetry.clock_result);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostBaseClockKhz",
                                   Slot->Telemetry.base_clock_khz);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostSlotCount",
                                   Slot->Telemetry.slot_count);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPollIntervalUs",
                                   Slot->Telemetry.poll_interval_us);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPollQueueSequence",
                                   (ULONG)Slot->PollQueueSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPollQueueFailureSequence",
                                   (ULONG)Slot->PollQueueFailureSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPollTimerDpcSequence",
                                   (ULONG)Slot->PollTimerDpcSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPollKickDpcSequence",
                                   (ULONG)Slot->PollKickDpcSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFastPollHitSequence",
                                   (ULONG)Slot->FastPollHitSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFastPollMissSequence",
                                   (ULONG)Slot->FastPollMissSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastFastPollAttempts",
                                   Slot->LastFastPollAttempts);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostMaximumFastPollAttempts",
                                   Slot->MaximumFastPollAttempts);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostCommandTraceSequence",
                                   (ULONG)Slot->CommandTraceSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostWriteProtectQuerySequence",
                                   (ULONG)Slot->WriteProtectQuerySequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastWriteProtectPresentState",
                                   Slot->LastWriteProtectPresentState);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastWriteProtectResult",
                                   Slot->LastWriteProtectResult);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstCommandIndex",
                                   Slot->Telemetry.first_command_index);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstCommandEvents",
                                   Slot->Telemetry.first_command_events);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstCommandErrors",
                                   Slot->Telemetry.first_command_errors);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPciPmCapabilityOffset",
                                   AppleSdHostPciPmResult.CapabilityOffset);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPciPmControlBefore",
                                   AppleSdHostPciPmResult.ControlBefore);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPciPmControlAfter",
                                   AppleSdHostPciPmResult.ControlAfter);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPciPmResetStatus",
                                   AppleSdHostPciPmResult.Status);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartProbeStatus",
                                   (ULONG)Slot->DartProbeStatus);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartBaseLow",
                                   (ULONG)APPLE_SDHOST_DART_PHYSICAL_BASE);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartBaseHigh",
                                   (ULONG)(APPLE_SDHOST_DART_PHYSICAL_BASE >> 32));
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartParams0",
                                   Slot->DartSnapshot.params0);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartParams4",
                                   Slot->DartSnapshot.params4);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartParams8",
                                   Slot->DartSnapshot.params8);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartParamsC",
                                   Slot->DartSnapshot.paramsc);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartProtect",
                                   Slot->DartSnapshot.protect);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartTcr",
                                   Slot->DartSnapshot.tcr);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartTtbr",
                                   Slot->DartSnapshot.ttbr);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartTlbCommand",
                                   Slot->DartSnapshot.tlb_command);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartBypassStatus",
                                   (ULONG)Slot->DartBypassStatus);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartBypassEnabled",
                                   Slot->DartBypassEnabled ? 1u : 0u);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDartRollbackStatus",
                                   (ULONG)Slot->DartDomain.rollback_status);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDmaEnabled",
                                   Slot->DmaEnabled ? 1u : 0u);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostAdmaRequestSequence",
                                   (ULONG)Slot->AdmaRequestSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostAdmaBuildStatus",
                                   Slot->LastAdmaBuildStatus);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostAdmaDescriptorCount",
                                   Slot->LastAdmaDescriptorCount);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostAdmaError",
                                   ntasi_sdhost_read32(&Slot->Bus,
                                                       NTASI_SDHOST_REG_ADMA_ERROR));
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPciBusInterfaceValid",
                                   Slot->PciBusInterfaceValid ? 1u : 0u);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostGliVendorStatus",
                                   (ULONG)Slot->GliVendorStatus);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostGliWtValue",
                                   Slot->GliWtValue);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostGliPeconfBefore",
                                   Slot->GliPeconfBefore);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostGliPeconfAfter",
                                   Slot->GliPeconfAfter);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostGliSerdesAfter",
                                   Slot->GliSerdesAfter);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPreInvertPresentState",
                                   Slot->PreInvertPresentState);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostCdSettleMs",
                                   Slot->CdSettleMs);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostInitClockControl",
                                   Slot->InitClockControl);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostToggleEventsSequence",
                                   (ULONG)Slot->ToggleEventsSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastToggleEventMask",
                                   Slot->LastToggleEventMask);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastToggleEnable",
                                   Slot->LastToggleEnable);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostCardChangeIsrSequence",
                                   (ULONG)Slot->CardChangeIsrSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastCardChangeBits",
                                   Slot->LastCardChangeBits);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastCardChangePresentState",
                                   Slot->LastCardChangePresentState);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostCardDetectQuerySequence",
                                   (ULONG)Slot->CardDetectQuerySequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastCardDetectPresentState",
                                   Slot->LastCardDetectPresentState);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostHighSpeedPllStatus",
                                   (ULONG)Slot->HighSpeedPllStatus);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostHighSpeedActualKhz",
                                   Slot->HighSpeedPllActualKhz);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostHighSpeedEnabled",
                                   Slot->HighSpeedEnabled ? 1u : 0u);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioCaptured",
                                   Slot->FirstPioCaptured ? 1u : 0u);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioCommandIndex",
                                   Slot->FirstPioCommandIndex);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioDirection",
                                   Slot->FirstPioDirection);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioBlockSize",
                                   Slot->FirstPioBlockSize);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioBlockCount",
                                   Slot->FirstPioBlockCount);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioData0",
                                   Slot->FirstPioData[0]);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioData1",
                                   Slot->FirstPioData[1]);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioData2",
                                   Slot->FirstPioData[2]);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioData3",
                                   Slot->FirstPioData[3]);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioInterruptStatus",
                                   Slot->FirstPioInterruptStatus);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioPresentState",
                                   Slot->FirstPioPresentState);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstPioResponse0",
                                   Slot->FirstPioResponse0);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastInterruptStatus",
                                   Slot->LastInterruptStatus);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureStatus",
                                   Slot->FailureStatus);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureKind",
                                   Slot->FailureKind);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureBusOperationType",
                                   Slot->FailureBusOperationType);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureRequestType",
                                   Slot->FailureRequestType);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureCommandIndex",
                                   Slot->FailureCommandIndex);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureArgument",
                                   Slot->FailureArgument);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureTransferType",
                                   Slot->FailureTransferType);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureTransferMethod",
                                   Slot->FailureTransferMethod);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureDirection",
                                   Slot->FailureDirection);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureBlockSize",
                                   Slot->FailureBlockSize);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureBlockCount",
                                   Slot->FailureBlockCount);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureRequiredEvents",
                                   Slot->FailureRequiredEvents);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailurePresentState",
                                   Slot->FailurePresentState);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureResponse0",
                                   Slot->FailureResponse0);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFailureSequence",
                                   (ULONG)Slot->FailureSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostExpectedSdioProbeTimeouts",
                                   Slot->ExpectedSdioProbeTimeouts);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostExpectedMmcProbeTimeouts",
                                   Slot->ExpectedMmcProbeTimeouts);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostBusyCurrentRequestType",
                                   Slot->BusyCurrentRequestType);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostBusyCurrentCommandIndex",
                                   Slot->BusyCurrentCommandIndex);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostBusyCurrentRequiredEvents",
                                   Slot->BusyCurrentRequiredEvents);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostBusyCurrentStatus",
                                   Slot->BusyCurrentStatus);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostBusyCurrentStallTicks",
                                   Slot->BusyCurrentStallTicks);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostBusySameRequest",
                                   Slot->BusySameRequest);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostTelemetrySequence",
                                   (ULONG)Slot->TelemetrySequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostRequestSequence",
                                   (ULONG)Slot->RequestSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostCompletionSequence",
                                   (ULONG)Slot->CompletionSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostBusOperationSequence",
                                   (ULONG)Slot->BusOperationSequence);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastRequestType",
                                   Slot->LastRequestType);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastRequestCommandIndex",
                                   Slot->LastRequestCommandIndex);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastRequestArgument",
                                   Slot->LastRequestArgument);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastRequestRequiredEvents",
                                   Slot->LastRequestRequiredEvents);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastCompletionStatus",
                                   Slot->LastCompletionStatus);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastCompletionCommandIndex",
                                   Slot->LastCompletionCommandIndex);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastCompletionEvents",
                                   Slot->LastCompletionEvents);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastCompletionErrors",
                                   Slot->LastCompletionErrors);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastBusOperationType",
                                   Slot->LastBusOperationType);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostLastBusOperationStatus",
                                   Slot->LastBusOperationStatus);

    ZwClose(key);
    Slot->TelemetryPublished = TRUE;
}

static VOID AppleSdHostQueueTelemetry(PAPPLE_SDHOST_SLOT Slot);

static VOID AppleSdHostTelemetryWorker(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;
    LARGE_INTEGER quietInterval;
    LONG sequence;
    ULONG attempts;

    UNREFERENCED_PARAMETER(DeviceObject);
    if (slot != NULL &&
        InterlockedCompareExchange(&slot->TelemetryStopping, 0, 0) == 0) {
        /* Card discovery can report several expected probe failures before the
         * decisive failure. Debounce briefly, but bound the worker so cleanup
         * can never wait indefinitely on a continuously failing device. */
        quietInterval.QuadPart = -250LL * 10LL * 1000LL;
        for (attempts = 0u; attempts < 8u; ++attempts) {
            sequence = InterlockedCompareExchange(&slot->TelemetrySequence, 0, 0);
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &quietInterval);
            if (sequence ==
                InterlockedCompareExchange(&slot->TelemetrySequence, 0, 0)) {
                break;
            }
        }
        AppleSdHostPublishTelemetry(slot);
    }
    if (slot != NULL) {
        InterlockedExchange(&slot->TelemetryWorkScheduled, 0);
        ExReleaseRundownProtection(&slot->DpcRundown);
    }
}

static VOID AppleSdHostQueueTelemetry(PAPPLE_SDHOST_SLOT Slot)
{
    if (Slot->TelemetryWorkItem == NULL ||
        InterlockedCompareExchange(&Slot->TelemetryStopping, 0, 0) != 0 ||
        InterlockedCompareExchange(&Slot->TelemetryWorkScheduled, 1, 0) != 0) {
        return;
    }
    if (!ExAcquireRundownProtection(&Slot->DpcRundown)) {
        InterlockedExchange(&Slot->TelemetryWorkScheduled, 0);
        return;
    }
    if (InterlockedCompareExchange(&Slot->TelemetryStopping, 0, 0) != 0) {
        InterlockedExchange(&Slot->TelemetryWorkScheduled, 0);
        ExReleaseRundownProtection(&Slot->DpcRundown);
        return;
    }

    IoQueueWorkItem(Slot->TelemetryWorkItem, AppleSdHostTelemetryWorker,
                    DelayedWorkQueue, Slot);
}

/* ------------------------------------------------------------------------ */
/* The width probe                                                           */
/* ------------------------------------------------------------------------ */

/* Reads CAPABILITIES three ways -- once as a dword through the core, and once
 * each as a halfword and a byte through the platform's OWN accessors, which is
 * what actually reaches the device at that width.  Passing the core's
 * synthesised sub-word values in would compare the shift/mask arithmetic
 * against itself and always answer Consistent.
 *
 * This is the one place in the driver that deliberately issues a sub-word
 * read.  It exists to measure the defect, it runs exactly once at start, and
 * its result is never used to steer any other code path -- the dword-only
 * discipline is unconditional whatever this says. */
static VOID AppleSdHostProbeWidth(PAPPLE_SDHOST_SLOT Slot)
{
    ULONG dword;
    ULONG half;
    ULONG byte;
    enum ntasi_sdhost_width verdict;

    if (Slot->RegisterBase == NULL) {
        return;
    }

    dword = SdPortReadRegisterUlong(Slot->RegisterBase, NTASI_SDHOST_REG_CAPABILITIES);
    half = SdPortReadRegisterUshort(Slot->RegisterBase, NTASI_SDHOST_REG_CAPABILITIES);
    byte = SdPortReadRegisterUchar(Slot->RegisterBase, NTASI_SDHOST_REG_CAPABILITIES);

    verdict = ntasi_sdhost_classify_width(dword, half, byte);

    ntasi_sdhost_telemetry_set_u32(&Slot->Telemetry, NTASI_SDHOST_SAMPLED_WIDTH_PROBE,
                                   &Slot->Telemetry.width_dword, dword);
    Slot->Telemetry.width_half = half;
    Slot->Telemetry.width_byte = byte;
    Slot->Telemetry.width_verdict = (uint32_t)verdict;

    SDHOST_LOG(DPFLTR_INFO_LEVEL,
               "width probe: dword %08x half %04x byte %02x verdict %u\n",
               dword, half, byte, (ULONG)verdict);
}

/* ------------------------------------------------------------------------ */
/* Poll timer -- the completion drain                                        */
/* ------------------------------------------------------------------------ */

static VOID AppleSdHostArmPollLocked(PAPPLE_SDHOST_SLOT Slot)
{
    LARGE_INTEGER due;

    if (Slot->PollArmed || Slot->CrashdumpMode) {
        return;
    }

    /* Relative, in 100 ns units.  First tick as soon as the timer resolution
     * allows; thereafter every PollIntervalMs. */
    due.QuadPart = -(LONGLONG)10000;
    Slot->PollArmed = TRUE;
    (VOID)KeSetTimerEx(&Slot->PollTimer, due, (LONG)Slot->PollIntervalMs,
                       &Slot->PollDpc);
    if (KeInsertQueueDpc(&Slot->PollKickDpc, NULL, NULL)) {
        InterlockedIncrement(&Slot->PollQueueSequence);
    } else {
        InterlockedIncrement(&Slot->PollQueueFailureSequence);
    }
}

static VOID AppleSdHostDisarmPollLocked(PAPPLE_SDHOST_SLOT Slot)
{
    if (!Slot->PollArmed) {
        return;
    }

    Slot->PollArmed = FALSE;
    (VOID)KeCancelTimer(&Slot->PollTimer);
}

/* ------------------------------------------------------------------------ */
/* Request handling                                                          */
/* ------------------------------------------------------------------------ */

static VOID AppleSdHostBuildCommand(const SDPORT_COMMAND *Source,
                                    struct ntasi_sdhost_command *Target)
{
    RtlZeroMemory(Target, sizeof(*Target));

    Target->index = Source->Index;

    switch (Source->Type) {
    case SdCommandTypeSuspend:
        Target->type = NtasiSdhostCommandSuspend;
        break;
    case SdCommandTypeResume:
        Target->type = NtasiSdhostCommandResume;
        break;
    case SdCommandTypeAbort:
        Target->type = NtasiSdhostCommandAbort;
        break;
    default:
        Target->type = NtasiSdhostCommandNormal;
        break;
    }

    switch (Source->ResponseType) {
    case SdResponseTypeNone:
        Target->response = NtasiSdhostResponseNone;
        break;
    case SdResponseTypeR1:
        Target->response = NtasiSdhostResponseR1;
        break;
    case SdResponseTypeR1B:
        Target->response = NtasiSdhostResponseR1B;
        break;
    case SdResponseTypeR2:
        Target->response = NtasiSdhostResponseR2;
        break;
    case SdResponseTypeR3:
        Target->response = NtasiSdhostResponseR3;
        break;
    case SdResponseTypeR4:
        Target->response = NtasiSdhostResponseR4;
        break;
    case SdResponseTypeR5:
        Target->response = NtasiSdhostResponseR5;
        break;
    case SdResponseTypeR5B:
        Target->response = NtasiSdhostResponseR5B;
        break;
    case SdResponseTypeR6:
        Target->response = NtasiSdhostResponseR6;
        break;
    default:
        Target->response = NtasiSdhostResponseNone;
        break;
    }

    switch (Source->TransferDirection) {
    case SdTransferDirectionRead:
        Target->direction = NtasiSdhostDirectionRead;
        break;
    case SdTransferDirectionWrite:
        Target->direction = NtasiSdhostDirectionWrite;
        break;
    default:
        Target->direction = NtasiSdhostDirectionNone;
        break;
    }

    switch (Source->TransferType) {
    case SdTransferTypeSingleBlock:
        Target->has_data = true;
        break;
    case SdTransferTypeMultiBlock:
    case SdTransferTypeMultiBlockNoStop:
        Target->has_data = true;
        Target->multi_block = true;
        break;
    default:
        break;
    }

    if (Target->multi_block && Source->TransferType != SdTransferTypeMultiBlockNoStop) {
        Target->auto_cmd12 = Source->UseAutoCmd12 ? true : false;
        Target->auto_cmd23 = Source->UseAutoCmd23 ? true : false;
    }

    /* ADMA2 rather than the data port.  Only meaningful for a data command;
     * required_events and the transfer-mode word both change with it. */
    Target->use_dma = (Target->has_data &&
                       Source->TransferMethod == SdTransferMethodSgDma)
                          ? true
                          : false;

    Target->block_size = Source->BlockSize;
    Target->block_count = Source->BlockCount;
}

/*
 * Convert SDPORT's scatter/gather list into the controller's ADMA2 descriptor
 * table, in the buffer SDPORT allocated for exactly this, and point the
 * controller at it.  Payload bytes are never copied: that is the entire
 * performance argument for this path over PIO.
 *
 * The addresses in the list are physical, and they are correct as written only
 * because this device's dart-apcie1 stream is in full bypass.
 */
static NTSTATUS AppleSdHostProgramAdma(PAPPLE_SDHOST_SLOT Slot,
                                       PSDPORT_REQUEST Request)
{
    struct ntasi_sdhost_adma2_v4_descriptor *table;
    struct ntasi_sdhost_sg_element *elements = Slot->AdmaElements;
    PSCATTER_GATHER_LIST list = Request->Command.ScatterGatherList;
    size_t descriptorCount = 0u;
    ULONG index;
    ULONG64 expected;
    int built;

    if (!Slot->DmaEnabled || list == NULL || list->NumberOfElements == 0u ||
        Request->Command.DmaVirtualAddress == NULL ||
        Request->Command.DmaPhysicalAddress.QuadPart == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (list->NumberOfElements > APPLE_SDHOST_ADMA_MAX_DESCRIPTORS) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    for (index = 0u; index < list->NumberOfElements; ++index) {
        elements[index].address =
            (uint64_t)list->Elements[index].Address.QuadPart;
        elements[index].length = list->Elements[index].Length;
    }

    /* Command.Length is what SDPORT built the scatter/gather list from, so it
     * is what the descriptors must add up to.  Cross-check it against the
     * block geometry rather than trusting either alone: a mismatch would
     * otherwise become a transfer that ends in the wrong place. */
    expected = (ULONG64)Request->Command.Length;
    if (expected == 0ull) {
        expected = (ULONG64)Request->Command.BlockSize *
                   (ULONG64)Request->Command.BlockCount;
    } else if (expected != (ULONG64)Request->Command.BlockSize *
                               (ULONG64)Request->Command.BlockCount) {
        return STATUS_INVALID_PARAMETER;
    }
    if (expected == 0ull) {
        return STATUS_INVALID_PARAMETER;
    }

    table = (struct ntasi_sdhost_adma2_v4_descriptor *)
        Request->Command.DmaVirtualAddress;
    built = ntasi_sdhost_build_adma2_v4(table,
                                        APPLE_SDHOST_ADMA_MAX_DESCRIPTORS,
                                        elements,
                                        (size_t)list->NumberOfElements,
                                        expected, &descriptorCount);
    if (built != NTASI_SDHOST_ADMA_OK || descriptorCount == 0u) {
        Slot->LastAdmaBuildStatus = (ULONG)built;
        return STATUS_INVALID_PARAMETER;
    }
    Slot->LastAdmaBuildStatus = (ULONG)NTASI_SDHOST_ADMA_OK;
    Slot->LastAdmaDescriptorCount = (ULONG)descriptorCount;

    /* Re-select ADMA2 on every request rather than once at init: a RESET_ALL
     * on the error-recovery path clears HOST_CONTROL, and a transfer issued
     * afterwards would run with DMA Enable set but no DMA mode selected. */
    ntasi_sdhost_set_adma2_select(&Slot->Bus, true);

    /* The table must be visible to the controller before its address is
     * published, and the address must be complete before the command word
     * starts the transfer. */
    KeMemoryBarrier();
    ntasi_sdhost_write32(
        &Slot->Bus, NTASI_SDHOST_REG_ADMA_ADDRESS_LOW,
        (uint32_t)Request->Command.DmaPhysicalAddress.QuadPart);
    ntasi_sdhost_write32(
        &Slot->Bus, NTASI_SDHOST_REG_ADMA_ADDRESS_HIGH,
        (uint32_t)((ULONG64)Request->Command.DmaPhysicalAddress.QuadPart >> 32));
    return STATUS_SUCCESS;
}

/* Moves the block SDPORT supplied for a StartTransfer request. */
static NTSTATUS AppleSdHostPioBlock(PAPPLE_SDHOST_SLOT Slot,
                                    PSDPORT_REQUEST Request)
{
    ULONG blockSize = Request->Command.BlockSize;
    ULONG index;
    ULONG words;
    PUCHAR buffer;
    BOOLEAN read;

    if (blockSize == 0u || blockSize > APPLE_SDHOST_PIO_MAX_BLOCK ||
        Request->Command.BlockCount == 0u ||
        Request->Command.DataBuffer == NULL)
        return STATUS_INVALID_PARAMETER;

    read = Request->Command.TransferDirection == SdTransferDirectionRead;
    if (!read &&
        Request->Command.TransferDirection != SdTransferDirectionWrite)
        return STATUS_INVALID_PARAMETER;

    buffer = Request->Command.DataBuffer;
    words = blockSize / sizeof(ULONG);

    if (words != 0u) {
        PULONG wordBuffer = (PULONG)(PVOID)buffer;

        /* Windows register-buffer accessors advance both pointers. The SDHCI
         * data port is a FIFO at one fixed address, so use count one exactly
         * as Microsoft's SDHC miniport does; a single count=words call walks
         * into unrelated registers after the first dword. */
        for (index = 0u; index < words; ++index) {
            if (read) {
                SdPortReadRegisterBufferUlong(
                    Slot->RegisterBase, NTASI_SDHOST_REG_BUFFER_DATA_PORT,
                    &wordBuffer[index], 1u);
            } else {
                SdPortWriteRegisterBufferUlong(
                    Slot->RegisterBase, NTASI_SDHOST_REG_BUFFER_DATA_PORT,
                    &wordBuffer[index], 1u);
            }
        }
    }

    /* A block size that is not a multiple of four is legal in SDHCI but never
     * produced by the SD block sizes this driver reports.  Move the tail
     * through one more dword rather than issuing a sub-word access to the data
     * port. */
    if ((blockSize % sizeof(ULONG)) != 0u) {
        ULONG tail = blockSize % sizeof(ULONG);
        ULONG scratch = 0;

        if (read) {
            scratch = SdPortReadRegisterUlong(Slot->RegisterBase,
                                              NTASI_SDHOST_REG_BUFFER_DATA_PORT);
            RtlCopyMemory(buffer + words * sizeof(ULONG), &scratch, tail);
        } else {
            RtlCopyMemory(&scratch, buffer + words * sizeof(ULONG), tail);
            SdPortWriteRegisterUlong(Slot->RegisterBase,
                                     NTASI_SDHOST_REG_BUFFER_DATA_PORT, scratch);
        }
    }

    if (!Slot->FirstPioCaptured) {
        ULONG captureLength = blockSize < sizeof(Slot->FirstPioData)
                                  ? blockSize
                                  : (ULONG)sizeof(Slot->FirstPioData);

        Slot->FirstPioCommandIndex = Request->Command.Index;
        Slot->FirstPioDirection = Request->Command.TransferDirection;
        Slot->FirstPioBlockSize = blockSize;
        Slot->FirstPioBlockCount = Request->Command.BlockCount;
        RtlZeroMemory(Slot->FirstPioData, sizeof(Slot->FirstPioData));
        RtlCopyMemory(Slot->FirstPioData, buffer, captureLength);
        Slot->FirstPioInterruptStatus = ntasi_sdhost_read32(
            &Slot->Bus, NTASI_SDHOST_REG_INT_STATUS);
        Slot->FirstPioPresentState = ntasi_sdhost_read32(
            &Slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
        Slot->FirstPioResponse0 = ntasi_sdhost_read32(
            &Slot->Bus, NTASI_SDHOST_REG_RESPONSE0);
        Slot->FirstPioCaptured = TRUE;
    }

    Request->Command.BlockCount--;
    if (Request->Command.BlockCount != 0u)
        Request->Command.DataBuffer += blockSize;
    return STATUS_SUCCESS;
}

static VOID AppleSdHostCompleteLocked(PAPPLE_SDHOST_SLOT Slot,
                                      PSDPORT_REQUEST *Completed,
                                      NTSTATUS *Status,
                                      NTSTATUS Result,
                                      ULONG Events,
                                      ULONG Errors)
{
    PSDPORT_REQUEST request = Slot->CurrentRequest;

    if (request != NULL && Slot->CurrentCommandTraceValid) {
        PAPPLE_SDHOST_COMMAND_TRACE_ENTRY trace =
            &Slot->CommandTrace[Slot->CurrentCommandTraceSlot];
        trace->CompletionStatus = (ULONG)Result;
        trace->CompletionEvents = Events;
        trace->CompletionErrors = Errors;
        trace->Response0 = ntasi_sdhost_read32(
            &Slot->Bus, NTASI_SDHOST_REG_RESPONSE0);
        trace->PresentState = ntasi_sdhost_read32(
            &Slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
        Slot->CurrentCommandTraceValid = FALSE;
    }

    if (request != NULL && !NT_SUCCESS(Result) &&
        Result != STATUS_MORE_PROCESSING_REQUIRED) {
        if (Result == STATUS_IO_TIMEOUT && request->Command.Index == 5u) {
            /* A memory-only card is expected not to answer the optional SDIO
             * probe. Count it, but never let it overwrite a real failure. */
            Slot->ExpectedSdioProbeTimeouts++;
        } else if (Result == STATUS_IO_TIMEOUT &&
                   request->Command.Index == 1u) {
            /* CMD1 is SDPORT's MMC fallback after SD detection has already
             * failed. This fixed SD slot has no MMC device, so preserve the
             * earlier SD failure that caused the fallback. */
            Slot->ExpectedMmcProbeTimeouts++;
        } else {
            Slot->FailureStatus = (ULONG)Result;
            Slot->FailureKind = 1u; /* asynchronous request completion */
            Slot->FailureBusOperationType = 0u;
            Slot->FailureRequestType = request->Type;
            Slot->FailureCommandIndex = request->Command.Index;
            Slot->FailureArgument = request->Command.Argument;
            Slot->FailureTransferType = request->Command.TransferType;
            Slot->FailureTransferMethod = request->Command.TransferMethod;
            Slot->FailureDirection = request->Command.TransferDirection;
            Slot->FailureBlockSize = request->Command.BlockSize;
            Slot->FailureBlockCount = request->Command.BlockCount;
            Slot->FailureRequiredEvents = request->RequiredEvents;
            Slot->FailurePresentState = ntasi_sdhost_read32(
                &Slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
            Slot->FailureResponse0 = ntasi_sdhost_read32(
                &Slot->Bus, NTASI_SDHOST_REG_RESPONSE0);
            InterlockedIncrement(&Slot->FailureSequence);
        }
    }

    *Completed = Slot->CurrentRequest;
    *Status = Result;

    if (request != NULL) {
        Slot->LastCompletionStatus = (ULONG)Result;
        Slot->LastCompletionCommandIndex = request->Command.Index;
        Slot->LastCompletionEvents = Events;
        Slot->LastCompletionErrors = Errors;
        InterlockedIncrement(&Slot->CompletionSequence);
        InterlockedIncrement(&Slot->TelemetrySequence);
    }

    Slot->CurrentRequest = NULL;
    Slot->StallTicks = 0;
    Slot->RequestDeadline = 0ull;
    Slot->PendingStatus = STATUS_SUCCESS;

    AppleSdHostDisarmPollLocked(Slot);
}

/* The shared body of the poll DPC and the (never-arriving) ISR DPC.  Returns
 * the request to complete, if any, so the completion happens outside the
 * lock. */
static VOID AppleSdHostServiceLocked(PAPPLE_SDHOST_SLOT Slot,
                                     ULONG Events,
                                     ULONG Errors,
                                     PSDPORT_REQUEST *Completed,
                                     NTSTATUS *Status)
{
    PSDPORT_REQUEST request = Slot->CurrentRequest;

    *Completed = NULL;
    *Status = STATUS_SUCCESS;

    if (request == NULL) {
        return;
    }

    if (Errors != 0u) {
        UCHAR reset = ntasi_sdhost_error_reset(Errors);
        NTSTATUS result;

        if (!ntasi_sdhost_telemetry_was_sampled(&Slot->Telemetry,
                                                NTASI_SDHOST_SAMPLED_FIRST_COMMAND)) {
            ntasi_sdhost_telemetry_set_u32(&Slot->Telemetry,
                                           NTASI_SDHOST_SAMPLED_FIRST_COMMAND,
                                           &Slot->Telemetry.first_command_index,
                                           request->Command.Index);
            Slot->Telemetry.first_command_events = Events;
            Slot->Telemetry.first_command_errors = Errors;
        }

        if (reset != 0u) {
            /* Bounded, and its verdict is discarded on purpose: the request is
             * failing either way, and a reset that will not settle must not
             * turn a failed request into a hung one. */
            (VOID)ntasi_sdhost_reset(&Slot->Bus, reset, NULL);
        }

        if ((Errors & (NTASI_SDHOST_ERR_CMD_TIMEOUT |
                       NTASI_SDHOST_ERR_DATA_TIMEOUT)) != 0u) {
            result = STATUS_IO_TIMEOUT;
        } else if ((Errors & (NTASI_SDHOST_ERR_CMD_CRC | NTASI_SDHOST_ERR_DATA_CRC |
                              NTASI_SDHOST_ERR_CMD_END_BIT |
                              NTASI_SDHOST_ERR_DATA_END_BIT)) != 0u) {
            result = STATUS_CRC_ERROR;
        } else {
            result = STATUS_IO_DEVICE_ERROR;
        }

        AppleSdHostCompleteLocked(Slot, Completed, Status, result, Events, Errors);
        return;
    }

    if (Events != 0u) {
        Slot->StallTicks = 0;
    } else {
        /* StallTicks is telemetry only.  The verdict is the deadline, because
         * a tick is not a fixed amount of time on this poll path. */
        Slot->StallTicks += 1u;
        if (Slot->RequestDeadline != 0ull &&
            KeQueryInterruptTime() >= Slot->RequestDeadline) {
            AppleSdHostCompleteLocked(Slot, Completed, Status, STATUS_IO_TIMEOUT,
                                      Events, Errors);
            return;
        }
        return;
    }

    request->RequiredEvents &= ~Events;

    if (!ntasi_sdhost_telemetry_was_sampled(&Slot->Telemetry,
                                            NTASI_SDHOST_SAMPLED_FIRST_COMMAND) &&
        (Events & NTASI_SDHOST_INT_CMD_COMPLETE) != 0u) {
        ntasi_sdhost_telemetry_set_u32(&Slot->Telemetry,
                                       NTASI_SDHOST_SAMPLED_FIRST_COMMAND,
                                       &Slot->Telemetry.first_command_index,
                                       request->Command.Index);
        Slot->Telemetry.first_command_events = Events;
        Slot->Telemetry.first_command_errors = 0;
    }

    if (request->RequiredEvents == 0u)
        AppleSdHostCompleteLocked(Slot, Completed, Status, Slot->PendingStatus,
                                  Events, Errors);
}

/* Reads and acknowledges the interrupt status.  This is the only reader of
 * 0x30, and it is a single dword: the normal status is the low half and the
 * error status the high half, so one 32-bit read gets both and one 32-bit
 * write-1-to-clear acknowledges both. */
static VOID AppleSdHostDrain(PAPPLE_SDHOST_SLOT Slot,
                             PULONG Events,
                             PULONG Errors,
                             PBOOLEAN CardChange,
                             PULONG Notifications)
{
    uint32_t raw;
    uint32_t events = 0;
    uint32_t errors = 0;
    uint32_t notifications = 0;
    bool cardChange = false;

    raw = ntasi_sdhost_read32(&Slot->Bus, NTASI_SDHOST_REG_INT_STATUS);
    Slot->LastInterruptStatus = raw;
    ntasi_sdhost_decode_interrupt(raw, &events, &errors, &cardChange,
                                  &notifications);

    if (events != 0u || errors != 0u || notifications != 0u) {
        ntasi_sdhost_write32(&Slot->Bus, NTASI_SDHOST_REG_INT_STATUS,
                             ntasi_sdhost_acknowledge(events | notifications,
                                                      errors, false));
    }

    *Events = events;
    *Errors = errors;
    *CardChange = FALSE;
    if (Notifications != NULL) {
        *Notifications = notifications;
    }
}

/* SDHCI exposes errors in register 0x32, the upper half of the combined
 * status dword. SDPORT uses the same bit order starting at bit zero. */
static ULONG AppleSdHostErrorsFromSdport(ULONG Errors)
{
    ULONG hardware = (Errors & 0x3FFu) << 16;

    /* Preserve an unfamiliar SDPORT error as a generic hardware failure; a
     * nonzero error must never become a successful completion. */
    if (hardware == 0u && Errors != 0u)
        hardware = NTASI_SDHOST_ERR_CURRENT_LIMIT;
    return hardware;
}

static VOID AppleSdHostPollRoutine(_In_ PKDPC Dpc,
                                   _In_opt_ PVOID Context,
                                   _In_opt_ PVOID Argument1,
                                   _In_opt_ PVOID Argument2)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;
    PSDPORT_REQUEST completed = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG events = 0;
    ULONG errors = 0;
    ULONG notifications = 0;
    ULONG attempt;
    ULONG attempts;
    BOOLEAN cardChange = FALSE;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Argument1);
    UNREFERENCED_PARAMETER(Argument2);

    if (slot == NULL) {
        return;
    }
    if (!ExAcquireRundownProtection(&slot->DpcRundown)) {
        return;
    }

    if (Dpc == &slot->PollKickDpc) {
        InterlockedIncrement(&slot->PollKickDpcSequence);
    } else {
        InterlockedIncrement(&slot->PollTimerDpcSequence);
    }

    KeAcquireSpinLockAtDpcLevel(&slot->Lock);
    if (slot->Stopping || slot->Suspended) {
        KeReleaseSpinLockFromDpcLevel(&slot->Lock);
        ExReleaseRundownProtection(&slot->DpcRundown);
        return;
    }
    for (attempt = 0u; attempt < APPLE_SDHOST_FAST_POLL_COUNT; ++attempt) {
        AppleSdHostDrain(slot, &events, &errors, &cardChange, &notifications);
        if (events != 0u || errors != 0u || cardChange ||
            notifications != 0u) {
            break;
        }
        if (attempt + 1u < APPLE_SDHOST_FAST_POLL_COUNT) {
            SdPortWait(APPLE_SDHOST_FAST_POLL_US);
        }
    }
    attempts = attempt < APPLE_SDHOST_FAST_POLL_COUNT
                   ? attempt + 1u
                   : APPLE_SDHOST_FAST_POLL_COUNT;
    slot->LastFastPollAttempts = attempts;
    if (attempts > slot->MaximumFastPollAttempts) {
        slot->MaximumFastPollAttempts = attempts;
    }
    if (events != 0u || errors != 0u || cardChange || notifications != 0u) {
        InterlockedIncrement(&slot->FastPollHitSequence);
    } else {
        InterlockedIncrement(&slot->FastPollMissSequence);
    }
    AppleSdHostServiceLocked(slot, events, errors, &completed, &status);
    KeReleaseSpinLockFromDpcLevel(&slot->Lock);

    if (completed != NULL) {
        AppleSdHostQueueTelemetry(slot);
        SdPortCompleteRequest(completed, status);

        /* SDPORT commonly submits the next PIO block synchronously from the
         * completion above.  If this was the immediate DPC, that submission
         * could not requeue the same KDPC while it was running, so hand the
         * next block to the other per-slot DPC.  Both objects execute on this
         * processor and the slot lock still serializes timer overlap. */
        KeAcquireSpinLockAtDpcLevel(&slot->Lock);
        if (slot->CurrentRequest != NULL && slot->PollArmed) {
            PKDPC next = Dpc == &slot->PollKickDpc
                             ? &slot->PollDpc
                             : &slot->PollKickDpc;
            (VOID)KeInsertQueueDpc(next, NULL, NULL);
        }
        KeReleaseSpinLockFromDpcLevel(&slot->Lock);
    }
    ExReleaseRundownProtection(&slot->DpcRundown);
}

/* ------------------------------------------------------------------------ */
/* Miniport callbacks                                                        */
/* ------------------------------------------------------------------------ */

_Use_decl_annotations_
static NTSTATUS AppleSdHostGetSlotCount(PSD_MINIPORT Miniport, PUCHAR SlotCount)
{
    UCHAR slotInformation = 0;
    NTSTATUS status;
    UCHAR count = 1;

    if (Miniport == NULL || SlotCount == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Miniport->ConfigurationInfo.BusType != SdBusTypePci) {
        /* This driver is bound to one PCI hardware ID.  If it ever finds
         * itself on another bus type, refuse rather than guess. */
        return STATUS_NOT_SUPPORTED;
    }

    /* This reset is best-effort. A cold controller may not expose native PCI
     * PM, but that must not prevent the ordinary SDHCI initialization path. */
    (VOID)AppleSdHostResetPciFunction(Miniport);

    /* PCI Slot Information Register at config 0x40: bits 6:4 are "number of
     * slots minus one".  Measured 0x00 on this part, i.e. one slot. */
    status = SdPortGetPciConfigSpace(Miniport, 0x40, &slotInformation,
                                     sizeof(slotInformation));
    if (NT_SUCCESS(status)) {
        count = (UCHAR)(((slotInformation >> 4) & 0x7u) + 1u);
    }

    if (count == 0u || count > MAX_SD_SLOTS) {
        count = 1;
    }

    /* One slot is all this driver supports.  Reporting more would have sdport
     * create slot extensions this code has never exercised. */
    if (count > 1u) {
        SDHOST_LOG(DPFLTR_WARNING_LEVEL,
                   "config 0x40 reports %u slots; driving only the first\n",
                   (ULONG)count);
        count = 1;
    }

    *SlotCount = count;
    return STATUS_SUCCESS;
}

/* Keep the SDHCI internal clock running (with SD bus clock and PLL off) so
 * GL9755's card-detect debouncer and CARD_INSERT/CARD_REMOVE MSI remain active
 * even after RESET_ALL or while the slot is idle. */
static VOID AppleSdHostEnsureInternalClock(PAPPLE_SDHOST_SLOT Slot)
{
    uint16_t control;

    if (Slot == NULL) {
        return;
    }

    control = ntasi_sdhost_read16(&Slot->Bus, NTASI_SDHOST_REG_CLOCK_CONTROL);
    if (control == 0xFFFFu) {
        return;
    }

    if ((control & NTASI_SDHOST_CLOCK_INTERNAL_ENABLE) == 0u) {
        ntasi_sdhost_write16(
            &Slot->Bus, NTASI_SDHOST_REG_CLOCK_CONTROL,
            (uint16_t)(control | NTASI_SDHOST_CLOCK_INTERNAL_ENABLE));
    }
    (VOID)ntasi_sdhost_wait_clock(&Slot->Bus, NULL);
}

/* Wait for GL9755's card-detect debouncer to flip PRESENT_STATE after
 * INVERT_CD changes polarity in PECONF, with the internal clock running. */
static VOID AppleSdHostSettleCardDetect(PAPPLE_SDHOST_SLOT Slot)
{
    ULONG elapsedMs = 0u;

    if (Slot == NULL || Slot->GliVendorStatus != NTASI_GLI9755_PLL_OK ||
        ((Slot->GliPeconfBefore ^ Slot->GliPeconfAfter) &
         NTASI_GLI9755_PECONF_INVERT_CD) == 0u ||
        Slot->PreInvertPresentState == 0xFFFFFFFFu) {
        return;
    }

    while (elapsedMs < 250u) {
        uint32_t state = ntasi_sdhost_read32(&Slot->Bus,
                                             NTASI_SDHOST_REG_PRESENT_STATE);
        if (state != 0xFFFFFFFFu &&
            ((state ^ Slot->PreInvertPresentState) &
             NTASI_SDHOST_STATE_CARD_INSERTED) != 0u &&
            (state & NTASI_SDHOST_STATE_CARD_STABLE) != 0u) {
            break;
        }
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            LARGE_INTEGER step;
            step.QuadPart = -5LL * 10LL * 1000LL;
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &step);
            elapsedMs += 5u;
        } else {
            SdPortWait(1000u);
            elapsedMs += 1u;
        }
    }
    Slot->CdSettleMs = elapsedMs;
}

_Use_decl_annotations_
static NTSTATUS AppleSdHostSlotInitialize(PVOID PrivateExtension,
                                          PHYSICAL_ADDRESS PhysicalBase,
                                          PVOID VirtualBase,
                                          ULONG Length,
                                          BOOLEAN CrashdumpMode)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    uint32_t capabilities;
    uint32_t capabilities2;
    uint32_t hostVersion;
    uint32_t presentState;
    uint32_t iterations = 0;
    enum ntasi_sdhost_poll reset;

    if (slot == NULL || VirtualBase == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(slot, sizeof(*slot));
    slot->RegisterBase = VirtualBase;
    slot->PhysicalBase = PhysicalBase;
    slot->RegisterLength = Length;
    slot->CrashdumpMode = CrashdumpMode;
    slot->PollIntervalMs = AppleSdHostPollInterval();

    KeInitializeSpinLock(&slot->Lock);
    KeInitializeTimerEx(&slot->PollTimer, SynchronizationTimer);
    KeInitializeDpc(&slot->PollDpc, AppleSdHostPollRoutine, slot);
    KeInitializeDpc(&slot->PollKickDpc, AppleSdHostPollRoutine, slot);
    ExInitializeRundownProtection(&slot->DpcRundown);

    AppleSdHostBindBus(slot);
    ntasi_sdhost_telemetry_init(&slot->Telemetry, APPLE_SDHOST_DRIVER_REVISION);
    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_POLL_INTERVAL,
                                   &slot->Telemetry.poll_interval_us,
                                   slot->PollIntervalMs * 1000u);

    if (!CrashdumpMode) {
        PSDPORT_SLOT_EXTENSION extension = CONTAINING_RECORD(
            PrivateExtension, SDPORT_SLOT_EXTENSION, PrivateExtension);
        slot->Miniport = extension->Miniport;
    }

    /* Acquire direct PCI BUS_INTERFACE_STANDARD from the lower PCI PDO so we
     * can unlock GL9755 extended config offset 0x800 and program CD/WP
     * polarity + vendor PLL cleanly before PRESENT_STATE is sampled. */
    slot->PreInvertPresentState = ntasi_sdhost_read32(
        &slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
    AppleSdHostAcquirePciBusInterface(slot);
    AppleSdHostInitGliVendor(slot);

    /* Inventory dart-apcie1 before SDPORT can request any transfer.  This map
     * is read-only and transient, and it is the gate on everything below: no
     * DART write happens unless this probe reports a stream this driver is
     * allowed to take over. */
    AppleSdHostProbeDart(slot);

    /* Then take that stream into full bypass, which is what makes the
     * controller's own scatter/gather addresses reach memory.  PIO remains the
     * fallback for every path that this does not enable. */
    AppleSdHostEnableDartBypass(slot, slot->Miniport);

    /* Measure the access width before doing anything that depends on it. */
    AppleSdHostProbeWidth(slot);

    /* A full controller reset.  Everything after this point reads through the
     * dword-only path, so unlike sdbus we can actually see the bits clear. */
    reset = ntasi_sdhost_reset(&slot->Bus, NTASI_SDHOST_RESET_ALL, &iterations);
    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_RESET_ALL,
                                   &slot->Telemetry.reset_result, (uint32_t)reset);
    slot->Telemetry.reset_iterations = iterations;

    if (reset == NtasiSdhostPollAllOnes) {
        /* The aperture is not decoding.  This is not a reset failure and must
         * not be reported as one. */
        SDHOST_LOG(DPFLTR_ERROR_LEVEL,
                   "BAR reads all-ones at %08x`%08x; aperture is not decoding\n",
                   PhysicalBase.HighPart, PhysicalBase.LowPart);
        AppleSdHostPublishTelemetry(slot);
        AppleSdHostDisableDartBypass(slot, slot->Miniport);
        AppleSdHostReleasePciBusInterface(slot);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    if (reset != NtasiSdhostPollSettled) {
        SDHOST_LOG(DPFLTR_ERROR_LEVEL, "RESET_ALL did not clear in %u polls\n",
                   iterations);
        AppleSdHostPublishTelemetry(slot);
        AppleSdHostDisableDartBypass(slot, slot->Miniport);
        AppleSdHostReleasePciBusInterface(slot);
        return STATUS_DEVICE_NOT_READY;
    }

    /* RESET_ALL clears CLOCK_CONTROL. Re-enable the internal clock (leaving
     * SD bus clock and PLL stopped) so GL9755's card-detect debouncer can
     * settle after PECONF polarity inversion and detect future hotplug. */
    AppleSdHostEnsureInternalClock(slot);
    AppleSdHostSettleCardDetect(slot);
    slot->InitClockControl = ntasi_sdhost_read16(&slot->Bus,
                                                 NTASI_SDHOST_REG_CLOCK_CONTROL);

    capabilities = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_CAPABILITIES);
    capabilities2 = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_CAPABILITIES2);
    hostVersion = ntasi_sdhost_read16(&slot->Bus, NTASI_SDHOST_REG_HOST_VERSION);
    presentState = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);

    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_CAPABILITIES,
                                   &slot->Telemetry.capabilities, capabilities);
    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_CAPABILITIES2,
                                   &slot->Telemetry.capabilities2, capabilities2);
    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_HOST_VERSION,
                                   &slot->Telemetry.host_version, hostVersion);
    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_PRESENT_STATE,
                                   &slot->Telemetry.present_state, presentState);

    if (!ntasi_sdhost_decode_caps(capabilities, capabilities2,
                                  (uint8_t)(hostVersion & 0xFFu), &slot->Caps)) {
        SDHOST_LOG(DPFLTR_ERROR_LEVEL, "capability word is all-ones; refusing\n");
        AppleSdHostPublishTelemetry(slot);
        AppleSdHostDisableDartBypass(slot, slot->Miniport);
        AppleSdHostReleasePciBusInterface(slot);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    if (slot->Caps.base_clock_sampled) {
        ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_BASE_CLOCK,
                                       &slot->Telemetry.base_clock_khz,
                                       slot->Caps.base_clock_khz);
    }

    /* ADMA2 needs three independent things to be true: the controller must
     * implement it, it must address 64 bits (the descriptor table and the
     * payload both live above 4 GiB on this machine), and the DART underneath
     * must be in bypass so the addresses in those descriptors mean what they
     * say.  Any one of them missing leaves the driver on PIO. */
    slot->DmaEnabled = (slot->DartBypassEnabled && slot->Caps.adma2 &&
                        slot->Caps.address_64bit)
                           ? TRUE
                           : FALSE;
    if (slot->DmaEnabled) {
        ntasi_sdhost_set_adma2_select(&slot->Bus, true);
    }

    /* High Speed is the GL9755's vendor PLL, not an SDHCI divider.  Program it
     * once here; the SDHCI-side enable bit follows SDPORT's SdSetBusSpeed. */
    AppleSdHostProgramHighSpeedPll(slot, slot->Miniport);

    /* Keep request completions on the bounded poll DPC (safe whether or not
     * MSI delivers), while signalling only CARD_INSERT/CARD_REMOVE so platforms
     * with working PCIe MSI get native SDPORT hotplug without racing the poll
     * path on request status bits. */
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS_ENABLE, 0xFFFFFFFFu);
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS, 0xFFFFFFFFu);
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_SIGNAL_ENABLE,
                         CrashdumpMode ? 0u : APPLE_SDHOST_CARD_CHANGE_SIGNAL_MASK);

    slot->CardPresent =
        (presentState & NTASI_SDHOST_STATE_CARD_INSERTED) != 0u ? TRUE : FALSE;

    AppleSdHostPublishTelemetry(slot);

    if (!CrashdumpMode) {
        PSDPORT_SLOT_EXTENSION extension = CONTAINING_RECORD(
            PrivateExtension, SDPORT_SLOT_EXTENSION, PrivateExtension);

        if (extension->Miniport != NULL &&
            extension->Miniport->ConfigurationInfo.DeviceObject != NULL) {
            slot->TelemetryWorkItem = IoAllocateWorkItem(
                (PDEVICE_OBJECT)extension->Miniport->ConfigurationInfo.DeviceObject);
        }
    }

    SDHOST_LOG(DPFLTR_INFO_LEVEL,
               "initialised: caps %08x/%08x version %04x base %u kHz poll %u ms\n",
               capabilities, capabilities2, hostVersion, slot->Caps.base_clock_khz,
               slot->PollIntervalMs);

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID AppleSdHostGetSlotCapabilities(PVOID PrivateExtension,
                                           PSDPORT_CAPABILITIES Capabilities)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;

    if (slot == NULL || Capabilities == NULL) {
        return;
    }

    RtlZeroMemory(Capabilities, sizeof(*Capabilities));

    Capabilities->SpecVersion = slot->Caps.spec_version;
    Capabilities->MaximumOutstandingRequests = 1;
    Capabilities->MaximumBlockSize = slot->Caps.max_block_size;
    Capabilities->MaximumBlockCount = 0xFFFFu;
    Capabilities->BaseClockFrequencyKhz = slot->Caps.base_clock_khz;
    Capabilities->TuningTimerCountInSeconds = 0;
    Capabilities->AlignmentRequirement = sizeof(ULONG) - 1u;

    if (slot->DmaEnabled) {
        /* Bound the request so its worst-case scatter/gather list always fits
         * the descriptor table.  Rejecting a legal transfer at issue time
         * because it produced too many elements would be a hard I/O failure,
         * so the limit is expressed here, where SDPORT can honour it. */
        ULONG maximumBlocks = APPLE_SDHOST_ADMA_MAX_TRANSFER_BYTES /
                              (slot->Caps.max_block_size != 0u
                                   ? slot->Caps.max_block_size
                                   : 512u);

        if (maximumBlocks == 0u) {
            maximumBlocks = 1u;
        }
        if (maximumBlocks < Capabilities->MaximumBlockCount) {
            Capabilities->MaximumBlockCount = (USHORT)maximumBlocks;
        }

        /* SDPORT allocates this much per request and hands the miniport both
         * its virtual and physical address; the descriptor table is built into
         * it in place and the payload is never copied. */
        Capabilities->DmaDescriptorSize = APPLE_SDHOST_ADMA_TABLE_BYTES;

        /* PIO stays the path for transfers small enough that a descriptor
         * table costs more than the copy it saves.  Above that, ADMA2 moves
         * the payload without the CPU touching it, which is the whole point:
         * the data port loop is what caps this driver, not the bus. */
        Capabilities->PioTransferMaxThreshold = slot->Caps.max_block_size;
        Capabilities->Flags.UsePioForRead = 1;
        Capabilities->Flags.UsePioForWrite = 1;
        Capabilities->Supported.ScatterGatherDma = 1u;
        Capabilities->Supported.Address64Bit = 1u;
    } else {
        /* Every transfer stays on the data port: without DART bypass the
         * controller's scatter/gather addresses do not reach memory. */
        Capabilities->DmaDescriptorSize = 0u;
        Capabilities->PioTransferMaxThreshold = MAXULONG;
        Capabilities->Flags.UsePioForRead = 1;
        Capabilities->Flags.UsePioForWrite = 1;
        Capabilities->Supported.ScatterGatherDma = 0u;
        Capabilities->Supported.Address64Bit = 0u;
    }

    /* GL9755 high speed is a protected vendor PLL transition, not an SDHCI
     * divider.  It is programmed once at slot init; advertise 50 MHz only if
     * that transition was performed and read back. */
    Capabilities->Supported.HighSpeed =
        (slot->HighSpeedEnabled && slot->Caps.high_speed) ? 1u : 0u;
    Capabilities->Supported.BusWidth8Bit = 0;
    /* Type B is the mandatory/default SD drive strength. It has no selector
     * bit to program, but SDPORT still requires the capability to be stated. */
    Capabilities->Supported.DriverTypeB = 1;
    Capabilities->Supported.Voltage33V = slot->Caps.voltage_33 ? 1u : 0u;
    Capabilities->Supported.Voltage30V = slot->Caps.voltage_30 ? 1u : 0u;

    /* UHS-I is deliberately not offered: it needs a 1.8V signalling switch and
     * a tuning sequence, neither of which has ever been exercised on this
     * board.  Advertising it would have sdport ask for both. */
    Capabilities->Supported.SignalingVoltage18V = 0;
    Capabilities->Supported.SDR50 = 0;
    Capabilities->Supported.SDR104 = 0;
    Capabilities->Supported.DDR50 = 0;
    Capabilities->Supported.HS200 = 0;
    Capabilities->Supported.HS400 = 0;
    Capabilities->Supported.TuningForSDR50 = 0;
    Capabilities->Supported.SoftwareTuning = 0;

    Capabilities->Supported.AutoCmd12 = 1;
    Capabilities->Supported.AutoCmd23 = 0;
    Capabilities->Supported.SaveContext = 1;
}

static NTSTATUS AppleSdHostSetClock(PAPPLE_SDHOST_SLOT Slot, ULONG FrequencyKhz)
{
    uint16_t control;
    uint32_t actual = 0;
    uint32_t iterations = 0;
    enum ntasi_sdhost_poll settled;

    /* Disable GL9755 vendor SSC/PLL before stopping or changing the SDHCI
     * clock, matching Linux sdhci_gl9755_set_clock. */
    if (Slot->PciBusInterfaceValid) {
        (VOID)AppleSdHostSetVendorPll(Slot, 0u);
    }

    if (FrequencyKhz == 0u) {
        /* Stop SD bus clock and PLL, but keep the internal clock running so
         * GL9755 card-detect debouncing and hotplug MSI stay live while idle. */
        ntasi_sdhost_write16(&Slot->Bus, NTASI_SDHOST_REG_CLOCK_CONTROL,
                             NTASI_SDHOST_CLOCK_INTERNAL_ENABLE);
        (VOID)ntasi_sdhost_wait_clock(&Slot->Bus, NULL);
        Slot->CurrentClockKhz = 0;
        return STATUS_SUCCESS;
    }

    ntasi_sdhost_write16(&Slot->Bus, NTASI_SDHOST_REG_CLOCK_CONTROL, 0u);

    if (!Slot->Caps.base_clock_sampled) {
        /* We never measured a base clock, so we cannot compute a divider.
         * Refuse rather than programme something invented. */
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    control = ntasi_sdhost_clock_control(Slot->Caps.base_clock_khz, FrequencyKhz,
                                         Slot->Caps.spec_version, &actual);
    if (control == 0u) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (FrequencyKhz >= APPLE_SDHOST_HIGH_SPEED_KHZ && Slot->HighSpeedEnabled) {
        NTSTATUS pllStatus = AppleSdHostSetVendorPll(
            Slot, APPLE_SDHOST_HIGH_SPEED_KHZ);
        if (!NT_SUCCESS(pllStatus)) {
            return pllStatus;
        }
    }

    settled = ntasi_sdhost_start_clock(
        &Slot->Bus, control,
        Slot->Caps.spec_version >= NTASI_SDHOST_SPEC_VERSION_410,
        &iterations);
    ntasi_sdhost_telemetry_set_u32(&Slot->Telemetry, NTASI_SDHOST_SAMPLED_CLOCK_SETTLE,
                                   &Slot->Telemetry.clock_result, (uint32_t)settled);
    Slot->Telemetry.clock_iterations = iterations;

    if (settled != NtasiSdhostPollSettled) {
        return STATUS_DEVICE_NOT_READY;
    }

    Slot->CurrentClockKhz = actual;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleSdHostWritePowerControl(PAPPLE_SDHOST_SLOT Slot, UCHAR Control)
{
    ULONG retries;

    for (retries = 0; retries < 100u; ++retries) {
        UCHAR observed;

        ntasi_sdhost_write8(&Slot->Bus, NTASI_SDHOST_REG_POWER_CONTROL, Control);
        observed = ntasi_sdhost_read8(&Slot->Bus, NTASI_SDHOST_REG_POWER_CONTROL);
        if (observed == 0xFFu) {
            return STATUS_DEVICE_NOT_CONNECTED;
        }
        if ((observed & NTASI_SDHOST_POWER_CONTROL_MASK) == Control) {
            Slot->CurrentPowerControl = Control;
            return STATUS_SUCCESS;
        }
        ntasi_sdhost_stall(&Slot->Bus, 1000u);
    }

    return STATUS_IO_TIMEOUT;
}

static NTSTATUS AppleSdHostApplyPower(PAPPLE_SDHOST_SLOT Slot,
                                      UCHAR Voltage,
                                      BOOLEAN On)
{
    struct ntasi_sdhost_power_sequence sequence;
    NTSTATUS status;

    if (On) {
        UCHAR current;

        if (!ntasi_sdhost_gl9755_power_sequence(Voltage, &sequence))
            return STATUS_DEVICE_CONFIGURATION_ERROR;

        current = ntasi_sdhost_read8(&Slot->Bus,
                                     NTASI_SDHOST_REG_POWER_CONTROL);
        if (current == 0xFFu)
            return STATUS_DEVICE_NOT_CONNECTED;
        /* Match Linux's software-cached host->pwr contract. A new driver
         * instance starts with a zero cache even if a previous instance left
         * the register powered, forcing the off/main/VDD2 sequence once. */
        if (Slot->CurrentPowerControl == sequence.both_rails &&
            current == sequence.both_rails) {
            ntasi_sdhost_set_bus_power_event(&Slot->Bus, true);
            return STATUS_SUCCESS;
        }
    }

    /* GL9755 deliberately transitions through an intermediate single-rail
     * state. Its bus-power detector must not turn that transition into an SD
     * request error; this brackets the sequence exactly like Linux gl9755. */
    ntasi_sdhost_set_bus_power_event(&Slot->Bus, false);
    status = AppleSdHostWritePowerControl(Slot, 0u);
    if (!NT_SUCCESS(status) || !On)
        return status;

    /* A power cycle must leave the card rail off long enough to discharge.
     * Linux's MMC core provides two 1 ms waits around a power cycle before
     * the GL9755 callback restores the rails.  SDPORT does not provide that
     * contract to a miniport, so enforce the same minimum here. */
    ntasi_sdhost_stall(&Slot->Bus, 2000u);

    status = AppleSdHostWritePowerControl(Slot, sequence.main_rail);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    ntasi_sdhost_stall(&Slot->Bus, 5000u);

    status = AppleSdHostWritePowerControl(Slot, sequence.both_rails);
    if (NT_SUCCESS(status)) {
        ntasi_sdhost_stall(&Slot->Bus, 5000u);
        ntasi_sdhost_set_bus_power_event(&Slot->Bus, true);
    }
    return status;
}

static NTSTATUS AppleSdHostSetVoltage(PAPPLE_SDHOST_SLOT Slot,
                                      SDPORT_BUS_VOLTAGE Voltage)
{
    switch (Voltage) {
    case SdBusVoltage33:
        if (!Slot->Caps.voltage_33)
            return STATUS_NOT_SUPPORTED;
        Slot->CurrentVoltage = NTASI_SDHOST_POWER_330;
        break;
    case SdBusVoltage30:
        if (!Slot->Caps.voltage_30)
            return STATUS_NOT_SUPPORTED;
        Slot->CurrentVoltage = NTASI_SDHOST_POWER_300;
        break;
    case SdBusVoltageOff:
        return AppleSdHostApplyPower(Slot, Slot->CurrentVoltage, FALSE);
    default:
        return STATUS_NOT_SUPPORTED;
    }

    return AppleSdHostApplyPower(Slot, Slot->CurrentVoltage, TRUE);
}

static NTSTATUS AppleSdHostSetPower(PAPPLE_SDHOST_SLOT Slot, BOOLEAN On)
{
    if (On && Slot->CurrentVoltage == 0u) {
        if (Slot->Caps.voltage_33)
            Slot->CurrentVoltage = NTASI_SDHOST_POWER_330;
        else if (Slot->Caps.voltage_30)
            Slot->CurrentVoltage = NTASI_SDHOST_POWER_300;
        else
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    return AppleSdHostApplyPower(Slot, Slot->CurrentVoltage, On);
}

static NTSTATUS AppleSdHostSetBusWidth(PAPPLE_SDHOST_SLOT Slot, SDPORT_BUS_WIDTH Width)
{
    uint8_t control = ntasi_sdhost_read8(&Slot->Bus, NTASI_SDHOST_REG_HOST_CONTROL);

    control &= (uint8_t)~(NTASI_SDHOST_CTRL_4BIT | NTASI_SDHOST_CTRL_8BIT);

    switch (Width) {
    case SdBusWidth1Bit:
        break;
    case SdBusWidth4Bit:
        control |= NTASI_SDHOST_CTRL_4BIT;
        break;
    default:
        /* 8-bit is eMMC only and this is an SD slot. */
        return STATUS_NOT_SUPPORTED;
    }

    ntasi_sdhost_write8(&Slot->Bus, NTASI_SDHOST_REG_HOST_CONTROL, control);
    Slot->CurrentBusWidth = (UCHAR)Width;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleSdHostSetBusSpeed(PAPPLE_SDHOST_SLOT Slot, SDPORT_BUS_SPEED Speed)
{
    uint8_t control = ntasi_sdhost_read8(&Slot->Bus, NTASI_SDHOST_REG_HOST_CONTROL);

    switch (Speed) {
    case SdBusSpeedNormal:
    case SdBusSpeedSDR12:
        control &= (uint8_t)~NTASI_SDHOST_CTRL_HIGH_SPEED;
        break;
    case SdBusSpeedHigh:
    case SdBusSpeedSDR25:
        /* The SDHCI bit alone does not make this part run at 50 MHz -- the
         * GL9755's vendor PLL does, and it is programmed once at slot init.
         * Setting High Speed Enable without that transition would tell the
         * card to clock faster than the host actually clocks it. */
        if (!Slot->Caps.high_speed || !Slot->HighSpeedEnabled) {
            return STATUS_NOT_SUPPORTED;
        }
        control |= NTASI_SDHOST_CTRL_HIGH_SPEED;
        break;
    default:
        /* Every UHS-I mode is refused; GetSlotCapabilities never offered one,
         * so reaching here means sdport asked for something we did not
         * advertise and the right answer is to say no rather than to try. */
        return STATUS_NOT_SUPPORTED;
    }

    ntasi_sdhost_write8(&Slot->Bus, NTASI_SDHOST_REG_HOST_CONTROL, control);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleSdHostResetBus(PAPPLE_SDHOST_SLOT Slot,
                                    SDPORT_RESET_TYPE Type)
{
    uint8_t mask;
    uint32_t iterations = 0u;
    enum ntasi_sdhost_poll settled;

    switch (Type) {
    case SdResetTypeAll:
        mask = NTASI_SDHOST_RESET_ALL;
        break;
    case SdResetTypeCmd:
        mask = NTASI_SDHOST_RESET_CMD;
        break;
    case SdResetTypeDat:
        mask = NTASI_SDHOST_RESET_DAT;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    settled = ntasi_sdhost_reset(&Slot->Bus, mask, &iterations);
    if (settled == NtasiSdhostPollAllOnes) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (settled != NtasiSdhostPollSettled) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (Type == SdResetTypeAll) {
        AppleSdHostEnsureInternalClock(Slot);
        ntasi_sdhost_write32(&Slot->Bus,
                             NTASI_SDHOST_REG_INT_STATUS_ENABLE, 0xFFFFFFFFu);
        ntasi_sdhost_write32(&Slot->Bus,
                             NTASI_SDHOST_REG_INT_STATUS, 0xFFFFFFFFu);
        ntasi_sdhost_write32(&Slot->Bus,
                             NTASI_SDHOST_REG_INT_SIGNAL_ENABLE,
                             Slot->CrashdumpMode
                                 ? 0u
                                 : APPLE_SDHOST_CARD_CHANGE_SIGNAL_MASK);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleSdHostFinishBusOperation(PAPPLE_SDHOST_SLOT Slot,
                                               SDPORT_BUS_OPERATION_TYPE Type,
                                               NTSTATUS Status)
{
    Slot->LastBusOperationType = (ULONG)Type;
    Slot->LastBusOperationStatus = (ULONG)Status;
    InterlockedIncrement(&Slot->BusOperationSequence);
    InterlockedIncrement(&Slot->TelemetrySequence);

    if (!NT_SUCCESS(Status)) {
        Slot->FailureStatus = (ULONG)Status;
        Slot->FailureKind = 2u; /* synchronous bus operation */
        Slot->FailureBusOperationType = (ULONG)Type;
        Slot->FailureRequestType = 0u;
        Slot->FailureCommandIndex = 0u;
        Slot->FailureArgument = 0u;
        Slot->FailureTransferType = 0u;
        Slot->FailureTransferMethod = 0u;
        Slot->FailureDirection = 0u;
        Slot->FailureBlockSize = 0u;
        Slot->FailureBlockCount = 0u;
        Slot->FailureRequiredEvents = 0u;
        Slot->FailurePresentState = ntasi_sdhost_read32(
            &Slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
        Slot->FailureResponse0 = ntasi_sdhost_read32(
            &Slot->Bus, NTASI_SDHOST_REG_RESPONSE0);
        InterlockedIncrement(&Slot->FailureSequence);
    }
    AppleSdHostQueueTelemetry(Slot);
    return Status;
}

_Use_decl_annotations_
static NTSTATUS AppleSdHostIssueBusOperation(PVOID PrivateExtension,
                                             PSDPORT_BUS_OPERATION BusOperation)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    NTSTATUS status = STATUS_SUCCESS;

    if (slot == NULL || BusOperation == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (BusOperation->Type) {
    case SdResetHw:
        /* SDPORT supplies only Type for this advisory operation and ignores
         * the callback result. There is no separate GL9755 reset line to
         * assert; RESET_ALL here destroys the live clock/power setup. */
        status = STATUS_SUCCESS;
        break;

    case SdResetHost:
        status = AppleSdHostResetBus(slot,
                                     BusOperation->Parameters.ResetType);
        break;

    case SdSetClock:
        status = AppleSdHostSetClock(slot,
                                     BusOperation->Parameters.FrequencyKhz);
        break;

    case SdSetPower:
        status = AppleSdHostSetPower(slot,
                                     BusOperation->Parameters.PowerEnabled);
        break;

    case SdSetVoltage:
        status = AppleSdHostSetVoltage(slot, BusOperation->Parameters.Voltage);
        break;

    case SdSetBusWidth:
        status = AppleSdHostSetBusWidth(slot,
                                        BusOperation->Parameters.BusWidth);
        break;

    case SdSetBusSpeed:
        status = AppleSdHostSetBusSpeed(slot,
                                        BusOperation->Parameters.BusSpeed);
        break;

    case SdSetSignalingVoltage:
        /* Only 3.3V is offered.  A request for 1.8V is a request for something
         * GetSlotCapabilities said we do not have. */
        if (BusOperation->Parameters.SignalingVoltage == SdSignalingVoltage33) {
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_NOT_SUPPORTED;
        }
        break;

    case SdSetDriverType:
        /* Type B is the SD default and has no selector bit. We advertise it,
         * so selecting it must succeed even though no register write occurs. */
        status = BusOperation->Parameters.DriverType == SdDriverTypeB
                     ? STATUS_SUCCESS
                     : STATUS_NOT_SUPPORTED;
        break;

    case SdSetDriveStrength:
        status = STATUS_NOT_SUPPORTED;
        break;

    case SdSetPresetValue:
        ntasi_sdhost_set_preset_value(
            &slot->Bus, BusOperation->Parameters.PresetValueEnabled != FALSE);
        status = STATUS_SUCCESS;
        break;

    case SdSetBlockGapInterrupt:
        ntasi_sdhost_set_block_gap_interrupt(
            &slot->Bus, BusOperation->Parameters.BlockGapIntEnabled != FALSE);
        status = STATUS_SUCCESS;
        break;

    case SdExecuteTuning:
        /* Tuning only exists for the UHS-I modes this driver does not offer. */
        status = STATUS_NOT_SUPPORTED;
        break;

    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    return AppleSdHostFinishBusOperation(slot, BusOperation->Type, status);
}

_Use_decl_annotations_
static BOOLEAN AppleSdHostGetCardDetectState(PVOID PrivateExtension)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    uint32_t state;

    if (slot == NULL) {
        return FALSE;
    }

    state = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
    if (state == 0xFFFFFFFFu) {
        /* Not a measurement.  Report "no card" rather than "card present"
         * so a dead aperture cannot start a bus scan. */
        return FALSE;
    }

    slot->CardPresent =
        (state & NTASI_SDHOST_STATE_CARD_INSERTED) != 0u ? TRUE : FALSE;
    slot->LastCardDetectPresentState = state;
    InterlockedIncrement(&slot->CardDetectQuerySequence);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        AppleSdHostPublishTelemetry(slot);
    } else {
        AppleSdHostQueueTelemetry(slot);
    }
    return slot->CardPresent;
}

_Use_decl_annotations_
static BOOLEAN AppleSdHostGetWriteProtectState(PVOID PrivateExtension)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    uint32_t state;
    BOOLEAN writeProtected;

    if (slot == NULL) {
        return FALSE;
    }

    state = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
    if (state == 0xFFFFFFFFu) {
        return FALSE;
    }

    /* SDPORT asks before it powers the card, when GL9755 PRESENT_STATE still
     * reports WRITE_PROTECT low.  SDPORT caches a TRUE result permanently for
     * this card session.  Treat the unpowered sample as unknown/writable; it
     * asks again after SdSetPower, when the physical lock input is valid. */
    writeProtected = FALSE;
    if (slot->CurrentPowerControl != 0u) {
        /* m1n1 programs GL9755's inverted WP polarity, so the resulting SDHCI
         * bit reads 1 for a writable card and 0 for a locked card. */
        writeProtected =
            (state & NTASI_SDHOST_STATE_WRITE_PROTECT) != 0u ? FALSE : TRUE;
    }
    slot->LastWriteProtectPresentState = state;
    slot->LastWriteProtectResult = writeProtected;
    InterlockedIncrement(&slot->WriteProtectQuerySequence);
    return writeProtected;
}

_Use_decl_annotations_
static BOOLEAN AppleSdHostInterrupt(PVOID PrivateExtension,
                                    PULONG Events,
                                    PULONG Errors,
                                    PBOOLEAN NotifyCardChange,
                                    PBOOLEAN NotifySdioInterrupt,
                                    PBOOLEAN NotifyTuning)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    uint32_t raw;
    uint32_t cardBits;

    /* Only CARD_INSERT and CARD_REMOVE are enabled in INT_SIGNAL_ENABLE.
     * Handle and W1C-acknowledge ONLY those two bits at DIRQL so we never
     * race with the bounded poll DPC that owns command/transfer bits. */
    if (slot == NULL) {
        return FALSE;
    }

    raw = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS);
    if (raw == 0xFFFFFFFFu) {
        return FALSE;
    }

    cardBits = raw & APPLE_SDHOST_CARD_CHANGE_SIGNAL_MASK;
    if (cardBits == 0u) {
        return FALSE;
    }

    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS, cardBits);
    slot->LastCardChangeBits = cardBits;
    slot->LastCardChangePresentState = ntasi_sdhost_read32(
        &slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
    InterlockedIncrement(&slot->CardChangeIsrSequence);

    if (Events != NULL) {
        *Events = 0u;
    }
    if (Errors != NULL) {
        *Errors = 0u;
    }
    if (NotifyCardChange != NULL) {
        *NotifyCardChange = TRUE;
    }
    if (NotifySdioInterrupt != NULL) {
        *NotifySdioInterrupt = FALSE;
    }
    if (NotifyTuning != NULL) {
        *NotifyTuning = FALSE;
    }

    return TRUE;
}

/* Absolute deadline for a request this driver is about to take ownership of,
 * strictly inside SDPORT's own.  The classification lives in the portable
 * core so it is exercised by the host tests rather than only asserted here. */
static ULONGLONG AppleSdHostRequestDeadline(const SDPORT_COMMAND *Command)
{
    return ntasi_sdhost_request_deadline((uint64_t)KeQueryInterruptTime(),
                                         (uint32_t)Command->TransferType,
                                         (uint32_t)Command->Index,
                                         (uint32_t)Command->Argument);
}

static NTSTATUS AppleSdHostFinishIssuedRequest(PAPPLE_SDHOST_SLOT Slot,
                                                PSDPORT_REQUEST Request,
                                                NTSTATUS Status)
{
    if (!NT_SUCCESS(Status)) {
        Slot->FailureStatus = (ULONG)Status;
        Slot->FailureKind = 3u; /* synchronous IssueRequest rejection */
        Slot->FailureBusOperationType = 0u;
        Slot->FailureRequestType = Request->Type;
        Slot->FailureCommandIndex = Request->Command.Index;
        Slot->FailureArgument = Request->Command.Argument;
        Slot->FailureTransferType = Request->Command.TransferType;
        Slot->FailureTransferMethod = Request->Command.TransferMethod;
        Slot->FailureDirection = Request->Command.TransferDirection;
        Slot->FailureBlockSize = Request->Command.BlockSize;
        Slot->FailureBlockCount = Request->Command.BlockCount;
        Slot->FailureRequiredEvents = Request->RequiredEvents;
        Slot->FailurePresentState = ntasi_sdhost_read32(
            &Slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
        Slot->FailureResponse0 = ntasi_sdhost_read32(
            &Slot->Bus, NTASI_SDHOST_REG_RESPONSE0);
        InterlockedIncrement(&Slot->FailureSequence);
        AppleSdHostQueueTelemetry(Slot);
    }
    return Status;
}

_Use_decl_annotations_
static NTSTATUS AppleSdHostIssueRequest(PVOID PrivateExtension, PSDPORT_REQUEST Request)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    struct ntasi_sdhost_command command;
    NTSTATUS status;
    uint32_t required = 0;
    uint32_t iterations = 0;
    enum ntasi_sdhost_poll settled;
    KIRQL irql;

    if (slot == NULL || Request == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (Request->Type) {
    case SdRequestTypeCommandNoTransfer:
    case SdRequestTypeCommandWithTransfer:
        AppleSdHostBuildCommand(&Request->Command, &command);
        if (command.has_data &&
            Request->Command.TransferMethod != SdTransferMethodPio &&
            !(command.use_dma && slot->DmaEnabled))
            return AppleSdHostFinishIssuedRequest(
                slot, Request, STATUS_NOT_SUPPORTED);

        settled = ntasi_sdhost_wait_state(
            &slot->Bus, ntasi_sdhost_required_clear_state(&command),
            &iterations);
        if (settled == NtasiSdhostPollAllOnes)
            return AppleSdHostFinishIssuedRequest(
                slot, Request, STATUS_DEVICE_NOT_CONNECTED);
        if (settled != NtasiSdhostPollSettled)
            return AppleSdHostFinishIssuedRequest(
                slot, Request, STATUS_DEVICE_NOT_READY);

        required = ntasi_sdhost_required_events(&command);
        break;

    case SdRequestTypeStartTransfer:
        if (Request->Command.TransferMethod == SdTransferMethodSgDma &&
            slot->DmaEnabled) {
            /* ADMA2 moved the entire payload and waited for TRANSFER_COMPLETE
             * during SdRequestTypeCommandWithTransfer. SDPORT still issues a
             * StartTransfer phase for every data command; complete it
             * immediately just like Microsoft's inbox SDHC miniport. */
            SdPortCompleteRequest(Request, STATUS_SUCCESS);
            return STATUS_SUCCESS;
        }
        if (Request->Command.TransferMethod != SdTransferMethodPio)
            return AppleSdHostFinishIssuedRequest(
                slot, Request, STATUS_NOT_SUPPORTED);
        break;

    default:
        return AppleSdHostFinishIssuedRequest(
            slot, Request, STATUS_NOT_SUPPORTED);
    }

    KeAcquireSpinLock(&slot->Lock, &irql);

    if (slot->Stopping) {
        KeReleaseSpinLock(&slot->Lock, irql);
        return STATUS_DELETE_PENDING;
    }

    if (slot->CurrentRequest != NULL) {
        slot->BusyCurrentRequestType = slot->CurrentRequest->Type;
        slot->BusyCurrentCommandIndex = slot->CurrentRequest->Command.Index;
        slot->BusyCurrentRequiredEvents = slot->CurrentRequest->RequiredEvents;
        slot->BusyCurrentStatus = (ULONG)slot->PendingStatus;
        slot->BusyCurrentStallTicks = slot->StallTicks;
        slot->BusySameRequest = slot->CurrentRequest == Request ? 1u : 0u;
        KeReleaseSpinLock(&slot->Lock, irql);
        return AppleSdHostFinishIssuedRequest(
            slot, Request, STATUS_DEVICE_BUSY);
    }

    slot->StallTicks = 0;

    if (Request->Type == SdRequestTypeCommandNoTransfer ||
        Request->Type == SdRequestTypeCommandWithTransfer) {
        LONG sequence = InterlockedIncrement(&slot->CommandTraceSequence);
        ULONG traceSlot = ((ULONG)sequence - 1u) %
                          APPLE_SDHOST_COMMAND_TRACE_COUNT;
        PAPPLE_SDHOST_COMMAND_TRACE_ENTRY trace =
            &slot->CommandTrace[traceSlot];

        RtlZeroMemory(trace, sizeof(*trace));
        trace->Sequence = (ULONG)sequence;
        trace->RequestType = Request->Type;
        trace->Index = Request->Command.Index;
        trace->Argument = Request->Command.Argument;
        trace->TransferType = Request->Command.TransferType;
        trace->TransferDirection = Request->Command.TransferDirection;
        trace->BlockSize = Request->Command.BlockSize;
        trace->BlockCount = Request->Command.BlockCount;
        trace->UseAutoCmd12 = Request->Command.UseAutoCmd12 ? 1u : 0u;
        trace->UseAutoCmd23 = Request->Command.UseAutoCmd23 ? 1u : 0u;
        trace->RequiredEvents = required;
        slot->CurrentCommandTraceSlot = traceSlot;
        slot->CurrentCommandTraceValid = TRUE;
    }

    if (Request->Type == SdRequestTypeStartTransfer) {
        status = AppleSdHostPioBlock(slot, Request);
        if (!NT_SUCCESS(status)) {
            KeReleaseSpinLock(&slot->Lock, irql);
            return AppleSdHostFinishIssuedRequest(slot, Request, status);
        }

        if (Request->Command.BlockCount != 0u) {
            required = Request->Command.TransferDirection ==
                               SdTransferDirectionRead
                           ? NTASI_SDHOST_INT_BUFFER_READ_READY
                           : NTASI_SDHOST_INT_BUFFER_WRITE_READY;
            slot->PendingStatus = STATUS_MORE_PROCESSING_REQUIRED;
        } else {
            required = NTASI_SDHOST_INT_TRANSFER_COMPLETE;
            slot->PendingStatus = STATUS_SUCCESS;
        }
    } else {
        slot->PendingStatus = STATUS_SUCCESS;

        /* A command starts with a clean status register while preserving any
         * pending hotplug card-change bits owned by the ISR. StartTransfer
         * must preserve the buffer-ready event that caused SDPORT to submit it. */
        ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS,
                             0xFFFFFFFFu & ~APPLE_SDHOST_CARD_CHANGE_SIGNAL_MASK);

        if (command.has_data) {
            ntasi_sdhost_write32(
                &slot->Bus, NTASI_SDHOST_REG_BLOCK_SIZE,
                ntasi_sdhost_encode_block(command.block_size,
                                          command.block_count));
            ntasi_sdhost_write8(&slot->Bus,
                                NTASI_SDHOST_REG_TIMEOUT_CONTROL, 0x0Eu);
        }

        /* The descriptor table and its address must both be in place before
         * the command word below starts the controller reading them. */
        if (command.use_dma) {
            status = AppleSdHostProgramAdma(slot, Request);
            if (!NT_SUCCESS(status)) {
                KeReleaseSpinLock(&slot->Lock, irql);
                return AppleSdHostFinishIssuedRequest(slot, Request, status);
            }
            InterlockedIncrement(&slot->AdmaRequestSequence);
        }

        ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_ARGUMENT,
                             Request->Command.Argument);
        ntasi_sdhost_write32(&slot->Bus,
                             NTASI_SDHOST_REG_TRANSFER_MODE,
                             ntasi_sdhost_encode_command(&command));
    }

    slot->CurrentRequest = Request;
    slot->RequestDeadline = AppleSdHostRequestDeadline(&Request->Command);
    if (Request->Type == SdRequestTypeStartTransfer)
        Request->RequiredEvents |= required;
    else
        Request->RequiredEvents = required;

    AppleSdHostArmPollLocked(slot);

    slot->LastRequestType = Request->Type;
    slot->LastRequestCommandIndex = Request->Command.Index;
    slot->LastRequestArgument = Request->Command.Argument;
    slot->LastRequestRequiredEvents = Request->RequiredEvents;
    InterlockedIncrement(&slot->RequestSequence);
    InterlockedIncrement(&slot->TelemetrySequence);

    KeReleaseSpinLock(&slot->Lock, irql);

    AppleSdHostQueueTelemetry(slot);

    return STATUS_PENDING;
}

_Use_decl_annotations_
static VOID AppleSdHostGetResponse(PVOID PrivateExtension,
                                   PSDPORT_COMMAND Command,
                                   PVOID ResponseBuffer)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    PULONG response = (PULONG)ResponseBuffer;
    ULONG count;
    ULONG index;

    if (slot == NULL || Command == NULL || ResponseBuffer == NULL) {
        return;
    }

    switch (Command->ResponseType) {
    case SdResponseTypeNone:
        return;
    case SdResponseTypeR2:
        count = 4;
        break;
    default:
        count = 1;
        break;
    }

    /* The response registers are natively 32 bits wide, so this needs no
     * special handling -- but it goes through the same accessor as everything
     * else so there is exactly one way to read this device. */
    for (index = 0; index < count; ++index) {
        response[index] = ntasi_sdhost_read32(
            &slot->Bus, NTASI_SDHOST_REG_RESPONSE0 + index * sizeof(ULONG));
    }
}

_Use_decl_annotations_
static VOID AppleSdHostRequestDpc(PVOID PrivateExtension,
                                  PSDPORT_REQUEST Request,
                                  ULONG Events,
                                  ULONG Errors)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    PSDPORT_REQUEST completed = NULL;
    NTSTATUS status = STATUS_SUCCESS;

    if (slot == NULL || Request == NULL) {
        return;
    }
    if (!ExAcquireRundownProtection(&slot->DpcRundown)) {
        return;
    }

    KeAcquireSpinLockAtDpcLevel(&slot->Lock);
    if (slot->CurrentRequest == Request) {
        AppleSdHostServiceLocked(slot, Events,
                                 AppleSdHostErrorsFromSdport(Errors),
                                 &completed, &status);
    }
    KeReleaseSpinLockFromDpcLevel(&slot->Lock);

    if (completed != NULL) {
        AppleSdHostQueueTelemetry(slot);
        SdPortCompleteRequest(completed, status);
    }
    ExReleaseRundownProtection(&slot->DpcRundown);
}

_Use_decl_annotations_
static VOID AppleSdHostToggleEvents(PVOID PrivateExtension, ULONG EventMask, BOOLEAN Enable)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;

    if (slot == NULL) {
        return;
    }

    slot->LastToggleEventMask = EventMask;
    slot->LastToggleEnable = Enable ? 1u : 0u;
    InterlockedIncrement(&slot->ToggleEventsSequence);

    /* Polling needs every status bit to latch even while SDPORT is not waiting
     * for that event. Only CARD_INSERT/CARD_REMOVE stay signalled for hotplug. */
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS_ENABLE,
                         0xFFFFFFFFu);
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_SIGNAL_ENABLE,
                         slot->CrashdumpMode
                             ? 0u
                             : APPLE_SDHOST_CARD_CHANGE_SIGNAL_MASK);
}

_Use_decl_annotations_
static VOID AppleSdHostClearEvents(PVOID PrivateExtension, ULONG EventMask)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    uint32_t hardwareMask;

    if (slot == NULL) {
        return;
    }

    hardwareMask = EventMask & NTASI_SDHOST_INT_NORMAL_MASK;
    if ((hardwareMask & SDPORT_EVENT_ERROR) != 0u)
        hardwareMask |= NTASI_SDHOST_ERR_MASK;
    hardwareMask &= (uint32_t)~SDPORT_EVENT_ERROR;

    /* 0x30 is write-1-to-clear. The error summary is read-only, so an SDPORT
     * request to clear it maps to the writable error-status half. */
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS, hardwareMask);
}

_Use_decl_annotations_
static VOID AppleSdHostSaveContext(PVOID PrivateExtension)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    KIRQL irql;

    if (slot == NULL || slot->CrashdumpMode) {
        return;
    }

    /* Disarm the poll timer and gate BAR0 reads before PCIe enters D3hot/S4. */
    KeAcquireSpinLock(&slot->Lock, &irql);
    slot->Suspended = TRUE;
    AppleSdHostDisarmPollLocked(slot);
    KeReleaseSpinLock(&slot->Lock, irql);
}

_Use_decl_annotations_
static VOID AppleSdHostRestoreContext(PVOID PrivateExtension)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    KIRQL irql;

    if (slot == NULL || slot->CrashdumpMode) {
        return;
    }

    /* Restore GL9755 vendor config (inverted CD/WP + SERDES), DART bypass,
     * High Speed PLL, internal clock, ADMA2 select, and interrupt masks after
     * a cold S4 boot. All helpers below use PCI bus interface / MMIO / stall
     * and are safe at <= DISPATCH_LEVEL. */
    AppleSdHostInitGliVendor(slot);
    AppleSdHostEnableDartBypass(slot, slot->Miniport);
    if (slot->DmaEnabled) {
        ntasi_sdhost_set_adma2_select(&slot->Bus, true);
    }
    AppleSdHostProgramHighSpeedPll(slot, slot->Miniport);
    AppleSdHostEnsureInternalClock(slot);
    AppleSdHostSettleCardDetect(slot);
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS_ENABLE, 0xFFFFFFFFu);
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS, 0xFFFFFFFFu);
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_SIGNAL_ENABLE,
                         APPLE_SDHOST_CARD_CHANGE_SIGNAL_MASK);

    KeAcquireSpinLock(&slot->Lock, &irql);
    slot->Suspended = FALSE;
    KeReleaseSpinLock(&slot->Lock, irql);
}

_Use_decl_annotations_
static NTSTATUS AppleSdHostPowerControlCallback(PSD_MINIPORT Miniport,
                                                LPCGUID PowerControlCode,
                                                PVOID InputBuffer,
                                                SIZE_T InputBufferSize,
                                                PVOID OutputBuffer,
                                                SIZE_T OutputBufferSize,
                                                PSIZE_T BytesReturned)
{
    UNREFERENCED_PARAMETER(Miniport);
    UNREFERENCED_PARAMETER(PowerControlCode);
    UNREFERENCED_PARAMETER(InputBuffer);
    UNREFERENCED_PARAMETER(InputBufferSize);
    UNREFERENCED_PARAMETER(OutputBuffer);
    UNREFERENCED_PARAMETER(OutputBufferSize);

    if (BytesReturned != NULL) {
        *BytesReturned = 0;
    }

    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
static VOID AppleSdHostCleanup(PSD_MINIPORT Miniport)
{
    UCHAR index;

    if (Miniport == NULL) {
        return;
    }

    for (index = 0; index < Miniport->SlotCount && index < MAX_SD_SLOTS; ++index) {
        PSDPORT_SLOT_EXTENSION extension = Miniport->SlotExtensionList[index];
        PAPPLE_SDHOST_SLOT slot;
        KIRQL irql;

        if (extension == NULL) {
            continue;
        }

        slot = (PAPPLE_SDHOST_SLOT)extension->PrivateExtension;
        if (slot == NULL) {
            continue;
        }

        /* Stop new passive work before draining the slot. Stop its timer and
         * wait only for this slot's DPC/work item. A global
         * KeFlushQueuedDpcs can block behind unrelated high-rate devices and
         * turn an SD-only PnP restart into a system-wide hang. */
        InterlockedExchange(&slot->TelemetryStopping, 1);
        KeAcquireSpinLock(&slot->Lock, &irql);
        slot->Stopping = TRUE;
        AppleSdHostDisarmPollLocked(slot);
        /* Cleanup is entered by SDPORT after it has begun owning teardown of
         * its intrusive request queues.  The miniport may make its private
         * pointer unreachable, but must not complete that request here: doing
         * so can remove the same SDPORT list entry twice and fast-fail in
         * sdport.sys. */
        slot->CurrentRequest = NULL;
        KeReleaseSpinLock(&slot->Lock, irql);

        (VOID)KeRemoveQueueDpc(&slot->PollDpc);
        (VOID)KeRemoveQueueDpc(&slot->PollKickDpc);
        NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
        ExWaitForRundownProtectionRelease(&slot->DpcRundown);
        if (slot->TelemetryWorkItem != NULL) {
            IoFreeWorkItem(slot->TelemetryWorkItem);
            slot->TelemetryWorkItem = NULL;
        }

        /* Silence hardware interrupt signals before tearing down DART and PCI
         * config interfaces. */
        ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_SIGNAL_ENABLE, 0u);

        /* Take the DART stream back out of bypass only once this slot can no
         * longer issue anything.  A stream left in bypass after unload would
         * let whatever owns this device next DMA anywhere in memory. */
        AppleSdHostDisableDartBypass(slot, Miniport);
        AppleSdHostReleasePciBusInterface(slot);
    }
}

/* ------------------------------------------------------------------------ */
/* Entry                                                                     */
/* ------------------------------------------------------------------------ */

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    SDPORT_INITIALIZATION_DATA initialization;

    RtlZeroMemory(&initialization, sizeof(initialization));
    initialization.StructureSize = sizeof(initialization);

    initialization.GetSlotCount = AppleSdHostGetSlotCount;
    initialization.GetSlotCapabilities = AppleSdHostGetSlotCapabilities;
    initialization.Interrupt = AppleSdHostInterrupt;
    initialization.IssueRequest = AppleSdHostIssueRequest;
    initialization.GetResponse = AppleSdHostGetResponse;
    initialization.RequestDpc = AppleSdHostRequestDpc;
    initialization.ToggleEvents = AppleSdHostToggleEvents;
    initialization.ClearEvents = AppleSdHostClearEvents;
    initialization.SaveContext = AppleSdHostSaveContext;
    initialization.RestoreContext = AppleSdHostRestoreContext;
    initialization.Initialize = AppleSdHostSlotInitialize;
    initialization.IssueBusOperation = AppleSdHostIssueBusOperation;
    initialization.GetCardDetectState = AppleSdHostGetCardDetectState;
    initialization.GetWriteProtectState = AppleSdHostGetWriteProtectState;
    initialization.PowerControlCallback = AppleSdHostPowerControlCallback;
    initialization.Cleanup = AppleSdHostCleanup;

    initialization.PrivateExtensionSize = sizeof(APPLE_SDHOST_SLOT);

    /* Crashdump would need the poll timer to work with the clock stopped and
     * DPCs not running.  It does not.  Claiming support would produce a
     * machine that cannot write a dump rather than one that writes it
     * elsewhere. */
    initialization.CrashdumpSupported = FALSE;

    return SdPortInitialize(DriverObject, RegistryPath, &initialization);
}
