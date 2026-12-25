/* SPDX-License-Identifier: MIT */
/*
 * KMDF integration for the T6020 port-0 T8110 DART IOMMU ACPI node
 * (ACPI\NTAS0011).
 *
 * The exact instance is source-pinned by the J414s platform contract:
 * pcie0_dart_0 at 0x594000000, length 0x4000, T8110 format, with the Wi-Fi
 * and Bluetooth requester IDs sharing SID 1. The second range is the 64-KiB
 * page-table carveout inherited from m1n1. This boundary stays read-only for
 * discovery, but it proves the live TTBR/TCR and exact deny-all table shape
 * before returning PnP success.
 *
 * HOW BOTH RANGES ARE DISCOVERED (changed 2026-07-30)
 * ---------------------------------------------------
 * They used to arrive as two CmResourceTypeMemory descriptors in the WDF
 * translated resource list, from a DRT0 _CRS. That could never work for the
 * carveout: it is loader-owned reserved DRAM (MemoryInitPeiLib publishes an
 * EFI_RESOURCE_SYSTEM_MEMORY resource HOB *and* an EfiReservedMemoryType
 * allocation HOB for it), and Windows' root memory arbiter does not hand a
 * device a range it already accounts for as system memory. The measured
 * result was CM_PROB_NORMAL_CONFLICT, and because a refused descriptor fails
 * the entire devnode there is no partial grant to fall back on.
 *
 * Mu therefore stopped publishing a _CRS for these ranges and exposes them as
 * integer methods on DRT0 instead. This driver evaluates those methods with
 * IOCTL_ACPI_EVAL_METHOD against its own PDO and maps the results with
 * MmMapIoSpaceEx. The addresses stay TRUE physical addresses, so every
 * physical-equality and CRC check of the wireless-handoff ABI v2 descriptor
 * below is unchanged and still the sole proof of authenticity -- ACPI, in
 * either form, only ever answered "where to look".
 *
 * The corresponding firmware is
 * Silicon/Apple/AppleSiliconPkg/Drivers/AcpiPlatformDxe/AcpiPlatform.c,
 * NtasiInstallWirelessDartTable(). The two sides must agree exactly; the
 * method names live in AppleDart.h and the decode/validation rules, with
 * their host tests, in AppleDartAcpiDiscoveryCore.{c,h}.
 *
 * A note on the register aperture specifically: unlike the carveout, it is
 * genuine MMIO outside DRAM, it does not overlap PCI0's producer windows
 * (0x5A0000000..0x5BFFFFFFF and 0x5C0000000..0x5FFFFFFFF), and nothing else
 * in these tables claims it -- so it is perfectly arbitrable and would be
 * legitimate to publish in a _CRS. It is not published there today only
 * because doing so buys nothing this driver needs while making device start
 * depend on an arbiter grant that has no fallback. If a later firmware
 * restores an aperture-only _CRS, this driver already accepts it: see the
 * single-descriptor branch in AppleDartEvtPrepareHardware, which requires it
 * to agree with DRTB/DRTL rather than preferring one silently.
 */

#include "AppleDart.h"

#include <acpiioct.h>

/*
 * AppleDart.h's APPLE_DART_J414S_PT_* offsets and
 * AppleDartWirelessHandoffCore.h's NTASI_DART_WIRELESS_HANDOFF_* offsets
 * describe the same carveout layout but are defined independently (one
 * names WDF-resource-facing constants, the other names the portable,
 * host-tested ABI). Tie them together so the two can never silently drift
 * apart.
 */
_Static_assert(APPLE_DART_J414S_PT_CARVEOUT_LENGTH ==
                   NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE,
               "carveout length must match the wireless handoff ABI reservation size");
_Static_assert(APPLE_DART_J414S_PT_L1_OFFSET ==
                   NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET,
               "L1 offset must match the wireless handoff ABI");
_Static_assert(APPLE_DART_J414S_PT_MSI_L2_OFFSET ==
                   NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET,
               "MSI L2 offset must match the wireless handoff ABI");
_Static_assert(APPLE_DART_J414S_PT_DESCRIPTOR_OFFSET ==
                   NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET,
               "descriptor offset must match the wireless handoff ABI");

/*
 * ANCHOR THE ACPI REPLY DECODE.
 *
 * AppleDartAcpiDiscoveryCore.c parses ACPI_EVAL_OUTPUT_BUFFER as raw bytes at
 * fixed offsets, because it must also build and run on the host where the WDK
 * does not exist. That is only safe if those offsets are the real ones, and
 * this project's standing rule is to verify struct offsets rather than trust a
 * transcribed header. So every constant the decoder uses is asserted here
 * against <acpiioct.h> itself, at compile time, in the one translation unit
 * that has both. If Microsoft ever changes the layout, this file stops
 * building instead of the driver silently reading an address out of the wrong
 * bytes.
 *
 * The only structural difference between V1 and V2 is ACPI_METHOD_ARGUMENT's
 * DataLength width (USHORT vs ULONG) and hence where Data begins.
 */
_Static_assert(FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER_V1, Signature) ==
                   NTASI_DART_ACPI_OUTPUT_SIGNATURE_OFFSET,
               "ACPI reply Signature offset");
_Static_assert(FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER_V1, Length) ==
                   NTASI_DART_ACPI_OUTPUT_LENGTH_OFFSET,
               "ACPI reply Length offset");
_Static_assert(FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER_V1, Count) ==
                   NTASI_DART_ACPI_OUTPUT_COUNT_OFFSET,
               "ACPI reply Count offset");
_Static_assert(FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER_V1, Argument) ==
                   NTASI_DART_ACPI_OUTPUT_ARGUMENT_OFFSET,
               "ACPI reply Argument offset (V1)");
_Static_assert(FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER_V2, Argument) ==
                   NTASI_DART_ACPI_OUTPUT_ARGUMENT_OFFSET,
               "ACPI reply Argument offset (V2)");
_Static_assert(FIELD_OFFSET(ACPI_METHOD_ARGUMENT_V1, Type) ==
                   NTASI_DART_ACPI_ARGUMENT_TYPE_OFFSET,
               "ACPI argument Type offset (V1)");
_Static_assert(FIELD_OFFSET(ACPI_METHOD_ARGUMENT_V2, Type) ==
                   NTASI_DART_ACPI_ARGUMENT_TYPE_OFFSET,
               "ACPI argument Type offset (V2)");
_Static_assert(FIELD_OFFSET(ACPI_METHOD_ARGUMENT_V1, DataLength) ==
                   NTASI_DART_ACPI_ARGUMENT_V1_DATA_LENGTH_OFFSET,
               "ACPI argument DataLength offset (V1)");
_Static_assert(FIELD_OFFSET(ACPI_METHOD_ARGUMENT_V2, DataLength) ==
                   NTASI_DART_ACPI_ARGUMENT_V2_DATA_LENGTH_OFFSET,
               "ACPI argument DataLength offset (V2)");
_Static_assert(FIELD_OFFSET(ACPI_METHOD_ARGUMENT_V1, Data) ==
                   NTASI_DART_ACPI_ARGUMENT_V1_DATA_OFFSET,
               "ACPI argument Data offset (V1)");
_Static_assert(FIELD_OFFSET(ACPI_METHOD_ARGUMENT_V2, Data) ==
                   NTASI_DART_ACPI_ARGUMENT_V2_DATA_OFFSET,
               "ACPI argument Data offset (V2)");
_Static_assert(ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ==
                   NTASI_DART_ACPI_OUTPUT_SIGNATURE_V1,
               "ACPI reply signature (V1)");
_Static_assert(ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE_V2 ==
                   NTASI_DART_ACPI_OUTPUT_SIGNATURE_V2,
               "ACPI reply signature (V2)");
_Static_assert(ACPI_METHOD_ARGUMENT_INTEGER ==
                   NTASI_DART_ACPI_ARGUMENT_TYPE_INTEGER,
               "ACPI integer argument type");
_Static_assert(ACPI_METHOD_ARGUMENT_BUFFER ==
                   NTASI_DART_ACPI_ARGUMENT_TYPE_BUFFER,
               "ACPI buffer argument type");
_Static_assert(APPLE_DART_ACPI_REPLY_BYTES >=
                   FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER_V2, Argument) +
                       FIELD_OFFSET(ACPI_METHOD_ARGUMENT_V2, Data) +
                       sizeof(ULONG64),
               "the reply buffer must hold one 64-bit integer argument");

/*
 * ACPI_EVAL_INPUT_BUFFER's MethodName is UCHAR[4] with no terminator, and
 * AppleDartEvaluateAcpiMethod() copies exactly four bytes out of each name.
 * A name that is not exactly four characters would either read past the end
 * of the literal or send a truncated name to acpi.sys, so pin all six here
 * rather than trusting that they were typed correctly. (Four characters plus
 * the literal's NUL is five bytes.)
 */
_Static_assert(sizeof(APPLE_DART_ACPI_METHOD_DART_BASE) == 5,
               "DRTB must be a four-character ACPI name segment");
_Static_assert(sizeof(APPLE_DART_ACPI_METHOD_DART_BASE_HIGH) == 5,
               "DRTH must be a four-character ACPI name segment");
_Static_assert(sizeof(APPLE_DART_ACPI_METHOD_DART_LENGTH) == 5,
               "DRTL must be a four-character ACPI name segment");
_Static_assert(sizeof(APPLE_DART_ACPI_METHOD_RESERVATION_BASE) == 5,
               "RSVB must be a four-character ACPI name segment");
_Static_assert(sizeof(APPLE_DART_ACPI_METHOD_RESERVATION_BASE_HIGH) == 5,
               "RSVH must be a four-character ACPI name segment");
_Static_assert(sizeof(APPLE_DART_ACPI_METHOD_RESERVATION_SIZE) == 5,
               "RSVS must be a four-character ACPI name segment");
_Static_assert(sizeof(((ACPI_EVAL_INPUT_BUFFER *)0)->MethodName) == 4,
               "ACPI method names are four bytes on the wire");

#ifndef APPLE_DART_ENABLE_DIAGNOSTICS
#define APPLE_DART_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_DART_ENABLE_DIAGNOSTICS
#define DART_LOG(_level, _format, ...)                                          \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                   \
               "AppleDart: " _format, __VA_ARGS__))
#else
#define DART_LOG(_level, _format, ...) do { } while (0)
#endif

/*
 * Mechanical WDF resource-list mapping helper -- generic, not a guessed
 * constant. Modeled on AppleSpi3Diag's AppleSpi3MapResource.
 *
 * WHY THESE MAPPINGS ARE NOW WRITABLE (they were PAGE_READONLY).
 *
 * drivers/AppleDart/DART_HANDOFF.md's consumer section says
 * "AppleDart.sys performs no MMIO write anywhere in this path. It maps both
 * resources PAGE_READONLY". That described the inventory-only driver, whose
 * entire job was to adopt and validate. This driver is now also the DART
 * *provider*, and the spec's own region-layout table already anticipates it:
 * the carveout's third page is "Reserved for the Windows-owned client L2
 * table ... a separate, still-unimplemented write path".
 *
 * The guarantee is therefore narrowed rather than dropped, and the narrowing
 * is enforced in code, not by convention:
 *
 *   - The carveout mapping is written only by AppleDartClientTableCore
 *     (client L2 leaf entries) and by the one L1[16] store in
 *     AppleDartClientServerStart/Stop. Nothing writes L1[127], the MSI L2
 *     page, or the descriptor page -- and ReleaseHardware proves the carveout
 *     is bit-identical to the inherited handoff again.
 *   - The register mapping is written only via AppleDartClientFlushSid1,
 *     which routes through AppleDartClientWriteIsPermitted() -- a host-tested
 *     predicate that admits exactly offset 0x80 with exactly the SID-1 flush
 *     value. TCR, TTBR, PROTECT and the stream enable/disable aliases are
 *     never written, so the inherited domain is still adopted, never
 *     reinstalled.
 *
 * Both stay PAGE_NOCACHE. For the register aperture that is required. For the
 * carveout it means every page-table store lands in DRAM without any cache
 * maintenance of its own, which is what makes the DART's table walker see it
 * -- the same property m1n1 gets from writing the tables through its
 * uncached identity map plus dma_wmb().
 */
static NTSTATUS
AppleDartMapResource(
    PAPPLE_DART_MMIO_CONTEXT Mmio,
    ULONG64 PhysicalBase,
    ULONG64 Length
    )
{
    PHYSICAL_ADDRESS physical;
    PUCHAR base;

    /*
     * Every caller reaches here only after
     * ntasi_dart_acpi_plan_validate() has bounded both ranges, so a truncated
     * or nonsensical address can never arrive at MmMapIoSpaceEx. The cast to
     * ULONG below is likewise safe by that validation (both lengths are exact
     * compile-time constants of the platform contract), but it is checked
     * rather than assumed.
     */
    if (PhysicalBase == 0 || Length == 0 || Length > MAXULONG)
        return STATUS_INVALID_PARAMETER;

    physical.QuadPart = (LONGLONG)PhysicalBase;
    base = MmMapIoSpaceEx(physical, (SIZE_T)Length,
                          PAGE_READWRITE | PAGE_NOCACHE);
    if (base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Mmio->Base = base;
    Mmio->Length = (ULONG)Length;
    Mmio->PhysicalBase = physical;
    return STATUS_SUCCESS;
}

static VOID
AppleDartUnmapResource(
    PAPPLE_DART_MMIO_CONTEXT Mmio
    )
{
    if (Mmio->Base != NULL) {
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
    }
    Mmio->Base = NULL;
    Mmio->Length = 0;
    Mmio->PhysicalBase.QuadPart = 0;
}

static int
AppleDartRead32(
    void *Context,
    uint32_t Offset,
    uint32_t *Value
    )
{
    PAPPLE_DART_DEVICE_CONTEXT context =
        (PAPPLE_DART_DEVICE_CONTEXT)Context;

    if (context == NULL || Value == NULL || context->Dart.Base == NULL ||
        Offset > context->Dart.Length - sizeof(ULONG))
        return -1;
    *Value = READ_REGISTER_ULONG((PULONG)(context->Dart.Base + Offset));
    return 0;
}

static int
AppleDartWrite32(
    void *Context,
    uint32_t Offset,
    uint32_t Value
    )
{
    PAPPLE_DART_DEVICE_CONTEXT context =
        (PAPPLE_DART_DEVICE_CONTEXT)Context;

    if (context == NULL || context->Dart.Base == NULL ||
        Offset > context->Dart.Length - sizeof(ULONG))
        return -1;
    WRITE_REGISTER_ULONG((PULONG)(context->Dart.Base + Offset), Value);
    return 0;
}

static int
AppleDartBarrier(
    void *Context
    )
{
    UNREFERENCED_PARAMETER(Context);
    KeMemoryBarrier();
    return 0;
}

static int
AppleDartResumeT8110WriteIsPermitted(
    uint32_t Offset,
    uint32_t Value
    )
{
    if (Offset == NTASI_DART_T8110_TLB_COMMAND_OFFSET)
        return Value == NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1;
    if (Offset == NTASI_DART_T8110_TTBR_SID1_OFFSET)
        return (Value & ~NTASI_DART_T8110_TTBR_ADDRESS_MASK) == NTASI_DART_T8110_TTBR_VALID;
    if (Offset == NTASI_DART_T8110_TCR_SID1_OFFSET)
        return Value == NTASI_DART_T8110_TCR_TRANSLATE_ENABLE;
    if (Offset == NTASI_DART_T8110_STREAM_ENABLE_OFFSET)
        return Value == NTASI_DART_T8110_STREAM_SID1_MASK;
    return 0;
}

/*
 * Register writes are intentionally absent from this inventory-only stage.
 * The domain sequencer owns the exact T8110 ordering, readback, timeout, and
 * rollback contract once endpoint bus mastering has been proven clear.
 */

/* ==========================================================================
 * Offline start telemetry (see AppleDartTelemetry.h)
 *
 * DART_LOG() is the right channel when someone is watching. This is the
 * channel for when nobody is: a fixed-width REG_BINARY under this driver's own
 * software key, carrying the portable core status codes that the devnode's
 * single STATUS_DEVICE_CONFIGURATION_ERROR throws away.
 *
 * Every write failure is logged rather than swallowed -- the same defect
 * AppleBcmWifiTelemetry.h records having found in AppleDisplay's version.
 * ========================================================================== */

static VOID
AppleDartInitTelemetry(
    PAPPLE_DART_DEVICE_CONTEXT Context
    )
{
    RtlZeroMemory(&Context->StartTelemetry, sizeof(Context->StartTelemetry));
    Context->StartTelemetry.signature = APPLE_DART_TELEMETRY_SIGNATURE;
    Context->StartTelemetry.version = APPLE_DART_TELEMETRY_VERSION;
    Context->StartTelemetry.size = (uint32_t)sizeof(Context->StartTelemetry);
    Context->StartTelemetry.stage = APPLE_DART_STAGE_DEVICE_ADD;
    Context->StartTelemetry.terminal_status = (int32_t)STATUS_PENDING;
}

VOID
AppleDartPublishTelemetry(
    PAPPLE_DART_DEVICE_CONTEXT Context,
    BOOLEAN Flush
    )
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_DART_TELEMETRY_VALUE);
    WDFKEY key;
    NTSTATUS status;

    /*
     * Snapshot the client-transport counters on EVERY publish, including the
     * bring-up ones that run long before any endpoint driver exists. That is
     * deliberate: it means the expected control code, the ABI version and the
     * two requester IDs are present in the record even when the failure
     * happened so early that no client ever called. A record that only carried
     * those constants once a client had arrived would be absent in exactly the
     * cases where they are needed to reason about why no client arrived.
     */
    AppleDartClientServerCaptureTelemetry(&Context->ClientServer,
                                          &Context->StartTelemetry);

    Context->StartTelemetry.flags = 0;
    if (Context->AcpiHighHalvesPublished)
        Context->StartTelemetry.flags |=
            APPLE_DART_TELEMETRY_FLAG_HIGH_HALVES_PUBLISHED;
    if (Context->AcpiValueWasReconstructed)
        Context->StartTelemetry.flags |=
            APPLE_DART_TELEMETRY_FLAG_VALUE_RECONSTRUCTED;
    if (Context->CrsApertureSeen)
        Context->StartTelemetry.flags |=
            APPLE_DART_TELEMETRY_FLAG_CRS_APERTURE_SEEN;
    if (Context->InventoryReady)
        Context->StartTelemetry.flags |=
            APPLE_DART_TELEMETRY_FLAG_INVENTORY_READY;
    if (Context->WirelessHandoffReady)
        Context->StartTelemetry.flags |=
            APPLE_DART_TELEMETRY_FLAG_HANDOFF_READY;
    if (Context->InheritedDomainReady)
        Context->StartTelemetry.flags |=
            APPLE_DART_TELEMETRY_FLAG_DOMAIN_READY;
    if (Context->HardwareReady)
        Context->StartTelemetry.flags |=
            APPLE_DART_TELEMETRY_FLAG_HARDWARE_READY;
    /*
     * Composed here, AFTER the `flags = 0` above, from the state the client
     * server captured a few lines earlier. It is redundant with
     * client_dispatch_marker on purpose: the flags line is the one an operator
     * (and the on-target ntasi-diag report) always reads, so a provider with
     * no route for IRP_MJ_INTERNAL_DEVICE_CONTROL says so without anyone
     * having to know which appended field to look at.
     */
    if (Context->ClientServer.InternalIoctlDispatchConfigured)
        Context->StartTelemetry.flags |=
            APPLE_DART_TELEMETRY_FLAG_INTERNAL_IOCTL_ROUTED;

    Context->StartTelemetry.dart_base = Context->AcpiPlan.dart_base;
    Context->StartTelemetry.dart_length = Context->AcpiPlan.dart_length;
    Context->StartTelemetry.reservation_base =
        Context->AcpiPlan.reservation_base;
    Context->StartTelemetry.reservation_size =
        Context->AcpiPlan.reservation_size;
    Context->StartTelemetry.acpi_eval_version =
        (uint32_t)Context->AcpiEvalVersion;
    Context->StartTelemetry.memory_resource_count =
        (uint32_t)Context->MemoryResourceCount;
    Context->StartTelemetry.interrupt_resource_count =
        (uint32_t)Context->InterruptResourceCount;
    Context->StartTelemetry.descriptor_l1_physical =
        Context->WirelessHandoffDescriptor.l1_physical;
    Context->StartTelemetry.descriptor_msi_l2_physical =
        Context->WirelessHandoffDescriptor.msi_l2_physical;
    Context->StartTelemetry.descriptor_l1_crc32 =
        Context->WirelessHandoffDescriptor.l1_crc32;
    Context->StartTelemetry.descriptor_msi_l2_crc32 =
        Context->WirelessHandoffDescriptor.msi_l2_crc32;
    Context->StartTelemetry.inherited_tcr_sid1 =
        Context->InheritedDomain.tcr_sid1;
    Context->StartTelemetry.inherited_ttbr_sid1 =
        Context->InheritedDomain.ttbr_sid1;
    Context->StartTelemetry.inherited_protect =
        Context->InheritedDomain.protect;

    status = WdfDeviceOpenRegistryKey(Context->Device, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status)) {
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "telemetry not published: cannot open the driver registry "
                 "key (0x%08lx)\n",
                 status);
        return;
    }
    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    (ULONG)sizeof(Context->StartTelemetry),
                                    &Context->StartTelemetry);
    if (!NT_SUCCESS(status)) {
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "telemetry not published: WdfRegistryAssignValue failed "
                 "(0x%08lx)\n",
                 status);
    }
    if (Flush) {
        HANDLE rawHandle = WdfRegistryWdmGetHandle(key);

        if (rawHandle != NULL)
            (VOID)ZwFlushKey(rawHandle);
    }
    WdfRegistryClose(key);
}

static VOID
AppleDartSetStage(
    PAPPLE_DART_DEVICE_CONTEXT Context,
    enum apple_dart_stage Stage
    )
{
    Context->StartTelemetry.stage = (uint32_t)Stage;
    AppleDartPublishTelemetry(Context, FALSE);
}

/* ==========================================================================
 * DRT0 integer-method evaluation
 * ========================================================================== */

/*
 * One evaluated method. `Present` distinguishes "the firmware does not
 * publish this method" (legal for the optional high-half methods) from "the
 * method returned zero", which are completely different diagnoses and used to
 * be indistinguishable.
 */
typedef struct _APPLE_DART_ACPI_VALUE {
    uint64_t Value;
    uint32_t WidthBytes;
    BOOLEAN Present;
} APPLE_DART_ACPI_VALUE;

/*
 * True for the statuses that mean "this ACPI implementation does not
 * understand this IOCTL", as opposed to "the method does not exist" or "the
 * evaluation failed". Only these cause a retry with the older IOCTL
 * generation; everything else is reported as-is so the log names the real
 * failure.
 */
static BOOLEAN
AppleDartAcpiIoctlUnsupported(
    NTSTATUS Status
    )
{
    return Status == STATUS_INVALID_DEVICE_REQUEST ||
           Status == STATUS_NOT_SUPPORTED ||
           Status == STATUS_INVALID_PARAMETER;
}

/*
 * Evaluate one four-character integer method on this device's own ACPI PDO.
 *
 * WDF specifics that matter here:
 *   - IOCTL_ACPI_EVAL_METHOD is an *internal* device control, so it must go
 *     out with WdfIoTargetSendInternalIoctlSynchronously, not the public
 *     variant (the same reason the DART client transport uses the internal
 *     form).
 *   - The target is WdfDeviceGetIoTarget(), the local I/O target, which is
 *     the next-lower device object -- i.e. the ACPI-enumerated PDO that owns
 *     DRT0's namespace node. Nothing has to be opened or looked up by name.
 *   - It is issued from EvtDevicePrepareHardware, which runs at
 *     PASSIVE_LEVEL, as ACPI evaluation requires.
 *   - A bounded timeout is attached so that a wedged ACPI path fails device
 *     start rather than hanging it forever.
 *
 * Two IOCTL generations are attempted, newest first, and the one that worked
 * is remembered in the device context. This is not gratuitous: the V1 and V2
 * replies differ in layout, and which of them this machine's acpi.sys accepts
 * -- and whether either returns a 64-bit integer intact -- is exactly what
 * could not be established without hardware.
 */
static NTSTATUS
AppleDartEvaluateAcpiMethod(
    PAPPLE_DART_DEVICE_CONTEXT Context,
    PCSTR MethodName,
    BOOLEAN Required,
    APPLE_DART_ACPI_VALUE *Result
    )
{
    /* Aligned by the ULONG64 member; the reply is read through a byte-wise,
     * offset-explicit decoder, but the transfer itself should still be
     * naturally aligned. */
    union {
        ULONG64 Alignment;
        UCHAR Bytes[APPLE_DART_ACPI_REPLY_BYTES];
    } reply;
    ACPI_EVAL_INPUT_BUFFER_V2 inputV2;
    ACPI_EVAL_INPUT_BUFFER inputV1;
    WDF_MEMORY_DESCRIPTOR inputDescriptor;
    WDF_MEMORY_DESCRIPTOR outputDescriptor;
    WDF_REQUEST_SEND_OPTIONS options;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    ULONG_PTR returned = 0;
    ULONG attempt;
    ULONG version = 0;
    int decodeStatus;

    RtlZeroMemory(Result, sizeof(*Result));

    for (attempt = 0; attempt < 2; attempt++) {
        ULONG candidate = (attempt == 0) ? (ULONG)NTASI_DART_ACPI_EVAL_V2
                                         : (ULONG)NTASI_DART_ACPI_EVAL_V1;
        ULONG ioctl;

        /* Once one generation has worked, never re-probe the other: a later
         * method silently answered by a different generation would be decoded
         * with the wrong layout. */
        if (Context->AcpiEvalVersion != 0 &&
            Context->AcpiEvalVersion != candidate)
            continue;

        RtlZeroMemory(&reply, sizeof(reply));
        if (candidate == (ULONG)NTASI_DART_ACPI_EVAL_V2) {
            RtlZeroMemory(&inputV2, sizeof(inputV2));
            inputV2.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE_V2;
            RtlCopyMemory(inputV2.MethodName, MethodName,
                          sizeof(inputV2.MethodName));
            WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inputDescriptor, &inputV2,
                                              (ULONG)sizeof(inputV2));
            ioctl = IOCTL_ACPI_EVAL_METHOD_V2;
        } else {
            RtlZeroMemory(&inputV1, sizeof(inputV1));
            inputV1.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
            RtlCopyMemory(inputV1.MethodName, MethodName,
                          sizeof(inputV1.MethodName));
            WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inputDescriptor, &inputV1,
                                              (ULONG)sizeof(inputV1));
            ioctl = IOCTL_ACPI_EVAL_METHOD;
        }

        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outputDescriptor, reply.Bytes,
                                          (ULONG)sizeof(reply.Bytes));
        WDF_REQUEST_SEND_OPTIONS_INIT(&options,
                                      WDF_REQUEST_SEND_OPTION_TIMEOUT);
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
            &options,
            WDF_REL_TIMEOUT_IN_SEC(APPLE_DART_ACPI_EVAL_TIMEOUT_SECONDS));

        returned = 0;
        status = WdfIoTargetSendInternalIoctlSynchronously(
            WdfDeviceGetIoTarget(Context->Device), NULL, ioctl,
            &inputDescriptor, &outputDescriptor, &options, &returned);
        if (NT_SUCCESS(status)) {
            version = candidate;
            break;
        }
        if (!AppleDartAcpiIoctlUnsupported(status))
            break;
    }

    if (!NT_SUCCESS(status)) {
        /*
         * Name the likely cause, but do not let the classification decide
         * whether start fails.
         *
         * An OPTIONAL method failing is never fatal, whatever the status.
         * Which NTSTATUS acpi.sys returns for "no such name in this device's
         * namespace" is not something this driver can pin down offline, and
         * getting that guess wrong would mean a new driver refuses to start
         * on a firmware image that predates DRTH/RSVH -- exactly the
         * combination this fallback exists to support. The required methods
         * are evaluated the same way, so a genuine transport problem still
         * surfaces loudly, on the very next call.
         */
        BOOLEAN absent = (status == STATUS_OBJECT_NAME_NOT_FOUND ||
                          status == STATUS_NOT_FOUND ||
                          status == STATUS_NOT_SUPPORTED ||
                          status == STATUS_INVALID_DEVICE_REQUEST);

        /* Same reason as WirelessHandoffStatusText()'s `reason` below:
         * DART_LOG() expands to nothing in a free build, which would leave
         * `absent` set-but-unread and fail /W4 /WX there and only there. */
        UNREFERENCED_PARAMETER(absent);

        if (!Required) {
            DART_LOG(DPFLTR_INFO_LEVEL,
                     "DRT0 method %s is not available on this firmware "
                     "(0x%08lx, %s); continuing without it. If a 64-bit "
                     "method result then comes back truncated there will be "
                     "no high half to repair it\n",
                     MethodName, status,
                     absent ? "method absent" : "evaluation failed");
            return STATUS_SUCCESS;
        }
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "DRT0 method %s could not be evaluated: 0x%08lx (%s). This "
                 "is the ACPI channel DRT0 uses instead of a _CRS; a missing "
                 "method means the firmware and this driver disagree about "
                 "the discovery ABI\n",
                 MethodName, status,
                 absent ? "method absent" : "evaluation failed");
        return status;
    }

    decodeStatus = ntasi_dart_acpi_decode_integer(
        reply.Bytes, sizeof(reply.Bytes), (size_t)returned, (int)version,
        &Result->Value, &Result->WidthBytes);
    if (decodeStatus != NTASI_DART_ACPI_OK) {
        PCSTR reason = ntasi_dart_acpi_status_text(decodeStatus);

        UNREFERENCED_PARAMETER(reason);
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "DRT0 method %s returned a reply this driver cannot read: "
                 "%s (status=%d, ioctl-v%lu, %Iu bytes)\n",
                 MethodName, reason, decodeStatus, version, (SIZE_T)returned);
        return STATUS_ACPI_INVALID_DATA;
    }

    Context->AcpiEvalVersion = version;
    Result->Present = TRUE;
    DART_LOG(DPFLTR_INFO_LEVEL,
             "DRT0 method %s = 0x%llx (%lu-bit, ioctl-v%lu)\n", MethodName,
             (unsigned long long)Result->Value,
             (ULONG)(Result->WidthBytes * 8u), version);
    return STATUS_SUCCESS;
}

/*
 * Evaluate every DRT0 method and compose the two 64-bit physical ranges.
 * Returns the plan in Context->AcpiPlan, fully validated, or fails with a log
 * line naming the exact method and the exact reason.
 */
static NTSTATUS
AppleDartDiscoverAcpiPlan(
    PAPPLE_DART_DEVICE_CONTEXT Context
    )
{
    APPLE_DART_ACPI_VALUE dartBase;
    APPLE_DART_ACPI_VALUE dartBaseHigh;
    APPLE_DART_ACPI_VALUE dartLength;
    APPLE_DART_ACPI_VALUE reservationBase;
    APPLE_DART_ACPI_VALUE reservationBaseHigh;
    APPLE_DART_ACPI_VALUE reservationSize;
    /* Both are initialized here, not just written by the composer: the
     * reservation is composed only if the aperture composed cleanly, so a
     * compiler that cannot see that ordering would otherwise flag
     * composedReservation as potentially uninitialized under /W4 /WX. */
    struct ntasi_dart_acpi_u64 composedDart = {0, 0};
    struct ntasi_dart_acpi_u64 composedReservation = {0, 0};
    NTSTATUS status;
    int coreStatus;

    RtlZeroMemory(&Context->AcpiPlan, sizeof(Context->AcpiPlan));
    Context->AcpiEvalVersion = 0;
    Context->AcpiHighHalvesPublished = FALSE;
    Context->AcpiValueWasReconstructed = FALSE;

#define APPLE_DART_EVAL(_name, _required, _out)                                \
    do {                                                                       \
        status = AppleDartEvaluateAcpiMethod(Context, (_name), (_required),     \
                                             (_out));                          \
        if (!NT_SUCCESS(status)) {                                             \
            Context->StartTelemetry.acpi_status = (int32_t)status;             \
            return status;                                                     \
        }                                                                      \
    } while (0)

    APPLE_DART_EVAL(APPLE_DART_ACPI_METHOD_DART_BASE, TRUE, &dartBase);
    APPLE_DART_EVAL(APPLE_DART_ACPI_METHOD_DART_BASE_HIGH, FALSE,
                    &dartBaseHigh);
    APPLE_DART_EVAL(APPLE_DART_ACPI_METHOD_DART_LENGTH, TRUE, &dartLength);
    APPLE_DART_EVAL(APPLE_DART_ACPI_METHOD_RESERVATION_BASE, TRUE,
                    &reservationBase);
    APPLE_DART_EVAL(APPLE_DART_ACPI_METHOD_RESERVATION_BASE_HIGH, FALSE,
                    &reservationBaseHigh);
    APPLE_DART_EVAL(APPLE_DART_ACPI_METHOD_RESERVATION_SIZE, TRUE,
                    &reservationSize);

#undef APPLE_DART_EVAL

    Context->AcpiHighHalvesPublished =
        (BOOLEAN)(dartBaseHigh.Present && reservationBaseHigh.Present);

    coreStatus = ntasi_dart_acpi_compose_u64(
        dartBase.Value, dartBaseHigh.Present ? 1 : 0, dartBaseHigh.Value,
        &composedDart);
    if (coreStatus == NTASI_DART_ACPI_OK)
        coreStatus = ntasi_dart_acpi_compose_u64(
            reservationBase.Value, reservationBaseHigh.Present ? 1 : 0,
            reservationBaseHigh.Value, &composedReservation);
    if (coreStatus != NTASI_DART_ACPI_OK) {
        PCSTR reason = ntasi_dart_acpi_status_text(coreStatus);

        UNREFERENCED_PARAMETER(reason);
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "DRT0 method pair cannot be composed: %s (status=%d) "
                 "DRTB=0x%llx DRTH=0x%llx RSVB=0x%llx RSVH=0x%llx\n", reason,
                 coreStatus, (unsigned long long)dartBase.Value,
                 (unsigned long long)dartBaseHigh.Value,
                 (unsigned long long)reservationBase.Value,
                 (unsigned long long)reservationBaseHigh.Value);
        Context->StartTelemetry.acpi_core_status = (int32_t)coreStatus;
        return STATUS_ACPI_INVALID_DATA;
    }

    Context->AcpiValueWasReconstructed =
        (BOOLEAN)(composedDart.reconstructed ||
                  composedReservation.reconstructed);
    if (Context->AcpiValueWasReconstructed) {
        DART_LOG(DPFLTR_WARNING_LEVEL,
                 "this ACPI build truncates 64-bit method results to 32 bits; "
                 "DRTH/RSVH restored the high halves (dart=%d "
                 "reservation=%d)\n",
                 composedDart.reconstructed,
                 composedReservation.reconstructed);
    }

    Context->AcpiPlan.dart_base = composedDart.value;
    Context->AcpiPlan.dart_length = dartLength.Value;
    Context->AcpiPlan.reservation_base = composedReservation.value;
    Context->AcpiPlan.reservation_size = reservationSize.Value;

    coreStatus = ntasi_dart_acpi_plan_validate(
        &Context->AcpiPlan, APPLE_DART_J414S_PCIE0_BASE,
        APPLE_DART_J414S_PCIE0_LENGTH, APPLE_DART_J414S_PT_CARVEOUT_LENGTH);
    if (coreStatus != NTASI_DART_ACPI_OK) {
        PCSTR reason = ntasi_dart_acpi_status_text(coreStatus);

        UNREFERENCED_PARAMETER(reason);
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "DRT0 discovery plan rejected: %s (status=%d) "
                 "dart=0x%llx/+0x%llx reservation=0x%llx/+0x%llx\n", reason,
                 coreStatus, (unsigned long long)Context->AcpiPlan.dart_base,
                 (unsigned long long)Context->AcpiPlan.dart_length,
                 (unsigned long long)Context->AcpiPlan.reservation_base,
                 (unsigned long long)Context->AcpiPlan.reservation_size);

        /*
         * The one failure mode that is neither a firmware bug nor a driver
         * bug but a property of this machine's ACPI implementation. Naming it
         * turns a second hardware boot into a firmware reflash.
         */
        if (!Context->AcpiHighHalvesPublished &&
            (ntasi_dart_acpi_is_truncation_of(dartBase.Value,
                                              APPLE_DART_J414S_PCIE0_BASE) ||
             coreStatus == NTASI_DART_ACPI_ERR_RESERVATION_TRUNCATED)) {
            DART_LOG(DPFLTR_ERROR_LEVEL,
                     "%s",
                     "diagnosis: this ACPI build returned 32-bit method "
                     "results for values that need 64 bits, and this firmware "
                     "publishes no DRTH/RSVH high-half methods to repair "
                     "them. Reflash Mu with the high-half methods; no driver "
                     "change is required\n");
        }
        Context->StartTelemetry.acpi_core_status = (int32_t)coreStatus;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    DART_LOG(DPFLTR_INFO_LEVEL,
             "stage=prepare-hardware acpi-plan: dart=0x%llx/+0x%llx "
             "reservation=0x%llx/+0x%llx ioctl-v%lu high-halves=%u "
             "reconstructed=%u\n",
             (unsigned long long)Context->AcpiPlan.dart_base,
             (unsigned long long)Context->AcpiPlan.dart_length,
             (unsigned long long)Context->AcpiPlan.reservation_base,
             (unsigned long long)Context->AcpiPlan.reservation_size,
             Context->AcpiEvalVersion, Context->AcpiHighHalvesPublished,
             Context->AcpiValueWasReconstructed);
    return STATUS_SUCCESS;
}

/*
 * Human-readable reason for a wireless-handoff-ABI-v2 rejection. Every
 * caller of ntasi_dart_wireless_handoff_validate() must be able to say
 * exactly why it failed closed, not just that it did.
 */
static PCSTR
WirelessHandoffStatusText(
    int Status
    )
{
    switch (Status) {
    case NTASI_DART_WIRELESS_HANDOFF_OK:
        return "ok";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_ARGUMENT:
        return "bad carveout pointer/length";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_ALIGN:
        return "carveout physical base is not 16-KiB aligned";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_SIGNATURE:
        return "descriptor signature is not 'NWH2' (no live m1n1 handoff?)";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_VERSION:
        return "descriptor ABI version is not 2";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_STRUCT_SIZE:
        return "descriptor structure_size is not 96 bytes";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_FLAGS:
        return "descriptor flags != INSTALLED";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_SID:
        return "descriptor sid is not 1";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_PAGE_SHIFT:
        return "descriptor page_shift is not 14 (16 KiB)";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVED_FIELD:
        return "descriptor reserved field is nonzero";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVATION_BASE:
        return "descriptor reservation_base does not match the ACPI-assigned "
               "physical base (stale or spoofed descriptor)";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVATION_SIZE:
        return "descriptor reservation_size is not 0x10000";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_PHYSICAL_TOP:
        return "descriptor physical_memory_top does not cover the reservation";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_L1_PHYSICAL:
        return "descriptor l1_physical is not reservation_base+0x0000";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_MSI_L2_PHYSICAL:
        return "descriptor msi_l2_physical is not reservation_base+0x4000";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_PHYSICAL:
        return "descriptor descriptor_physical is not reservation_base+0xc000";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_DART_BASE:
        return "descriptor dart_base does not match the DART register "
               "resource's physical base";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_CRC:
        return "descriptor self-CRC32 mismatch (corrupt/incomplete publish)";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_L1_CRC:
        return "L1 table page CRC32 mismatch";
    case NTASI_DART_WIRELESS_HANDOFF_ERR_MSI_L2_CRC:
        return "MSI L2 table page CRC32 mismatch";
    default:
        return "unrecognized status";
    }
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleDartEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

static VOID AppleDartEnsureHardwareRestored(PVOID Context);

NTSTATUS
AppleDartEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_DART_DEVICE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleDartEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleDartEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleDartEvtD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                             APPLE_DART_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleDartGetContext(device);
    context->Device = device;
    AppleDartInitTelemetry(context);
    context->DartParams = NULL;
    context->InventoryReady = FALSE;
    context->InheritedDomainReady = FALSE;
    context->WirelessHandoffReady = FALSE;
    context->HardwareReady = FALSE;

    /*
     * Publish the client interface here, before any resource is known, so a
     * wireless endpoint driver that happens to start first can find the
     * interface and register for its arrival rather than having to poll. Every
     * request is refused with NTASI_DART_CLIENT_ERR_NOT_READY until
     * PrepareHardware has validated the inherited domain, so an early client
     * gets a specific, actionable answer instead of a missing interface.
     */
    status = AppleDartClientServerCreate(&context->ClientServer, device);
    if (!NT_SUCCESS(status)) {
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "DART client provider could not be created (0x%08lx); "
                 "wireless endpoints will have no DMA provider\n",
                 status);
        return status;
    }
    AppleDartClientServerSetHardwareRestoreCallback(
        &context->ClientServer, AppleDartEnsureHardwareRestored, context);

    return STATUS_SUCCESS;
}

NTSTATUS
AppleDartEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_DART_DEVICE_CONTEXT context = AppleDartGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    ULONG memoryResources = 0;
    ULONG interruptResources = 0;
    ULONG64 crsBase = 0;
    ULONG64 crsLength = 0;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    context->InventoryReady = FALSE;
    context->InheritedDomainReady = FALSE;
    context->WirelessHandoffReady = FALSE;
    context->HardwareReady = FALSE;
    RtlZeroMemory(&context->Dart, sizeof(context->Dart));
    RtlZeroMemory(&context->PageTables, sizeof(context->PageTables));
    RtlZeroMemory(&context->InheritedDomain,
                  sizeof(context->InheritedDomain));
    RtlZeroMemory(&context->WirelessHandoffDescriptor,
                  sizeof(context->WirelessHandoffDescriptor));
    context->DartParams = NULL;
    context->MemoryResourceCount = 0;
    context->InterruptResourceCount = 0;
    context->CrsApertureSeen = FALSE;

    /*
     * Inventory whatever DRT0's _CRS did contain, which for the firmware this
     * driver targets is nothing at all.
     *
     * Exactly two shapes are legal, and no others:
     *   0 memory descriptors -- the current contract; both ranges come from
     *     the integer methods.
     *   1 memory descriptor  -- a firmware that additionally publishes the
     *     register aperture as an arbitrable resource. It is accepted only if
     *     it agrees with DRTB/DRTL exactly (checked below, after the methods
     *     have been evaluated).
     * The page-table carveout must never appear here again: it is reserved
     * DRAM, the arbiter cannot grant it, and a devnode that asks for it does
     * not start at all.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;

        if (descriptor->Type == CmResourceTypeInterrupt) {
            interruptResources++;
            continue;
        }
        if (descriptor->Type != CmResourceTypeMemory)
            continue;

        memoryResources++;
        crsBase = (ULONG64)descriptor->u.Memory.Start.QuadPart;
        crsLength = (ULONG64)descriptor->u.Memory.Length;

        DART_LOG(DPFLTR_INFO_LEVEL,
                 "resource[%lu] memory PA=%08lx:%08lx length=0x%lx\n", index,
                 descriptor->u.Memory.Start.HighPart,
                 descriptor->u.Memory.Start.LowPart,
                 descriptor->u.Memory.Length);
    }

    context->MemoryResourceCount = memoryResources;
    context->InterruptResourceCount = interruptResources;

    if (interruptResources != 0 || memoryResources > 1) {
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "DRT0 published an unusable resource list: memory-count=%lu "
                 "interrupt-count=%lu. This driver expects either no _CRS at "
                 "all or a single memory descriptor for the register "
                 "aperture, and never an interrupt\n",
                 memoryResources, interruptResources);
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        context->StartTelemetry.resources_status = (int32_t)status;
        goto Exit;
    }
    AppleDartSetStage(context, APPLE_DART_STAGE_RESOURCES_INVENTORIED);

    /*
     * Discover both physical ranges from DRT0's integer methods. This is the
     * half of the firmware/driver contract that was missing and is why
     * ACPI\NTAS0011 failed start with STATUS_DEVICE_CONFIGURATION_ERROR and
     * zero resources: the driver was still looking for descriptors that
     * deliberately no longer exist.
     */
    status = AppleDartDiscoverAcpiPlan(context);
    if (!NT_SUCCESS(status))
        goto Exit;
    AppleDartSetStage(context, APPLE_DART_STAGE_ACPI_PLAN);

    if (memoryResources == 1) {
        int crsStatus = ntasi_dart_acpi_plan_matches_crs(&context->AcpiPlan,
                                                         crsBase, crsLength);

        if (crsStatus != NTASI_DART_ACPI_OK) {
            PCSTR reason = ntasi_dart_acpi_status_text(crsStatus);

            UNREFERENCED_PARAMETER(reason);
            DART_LOG(DPFLTR_ERROR_LEVEL,
                     "DRT0's _CRS memory descriptor 0x%llx/+0x%llx "
                     "contradicts its own methods: %s (status=%d)\n",
                     (unsigned long long)crsBase,
                     (unsigned long long)crsLength, reason, crsStatus);
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            context->StartTelemetry.crs_core_status = (int32_t)crsStatus;
            goto Exit;
        }
        context->CrsApertureSeen = TRUE;
        DART_LOG(DPFLTR_INFO_LEVEL, "%s",
                 "DRT0 also published the register aperture as an arbitrated "
                 "_CRS resource, and it agrees with DRTB/DRTL\n");
    }
    AppleDartSetStage(context, APPLE_DART_STAGE_CRS_CROSSCHECK);

    /*
     * Map both TRUE physical ranges. The carveout's base is whatever m1n1
     * chose this boot and RSVB reported -- never a compiled constant -- and
     * the alignment/floor/size invariants that make it safe to map were
     * already enforced by ntasi_dart_acpi_plan_validate().
     */
    status = AppleDartMapResource(&context->Dart, context->AcpiPlan.dart_base,
                                  context->AcpiPlan.dart_length);
    if (!NT_SUCCESS(status)) {
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "could not map the T8110 register aperture 0x%llx/+0x%llx: "
                 "0x%08lx\n",
                 (unsigned long long)context->AcpiPlan.dart_base,
                 (unsigned long long)context->AcpiPlan.dart_length, status);
        context->StartTelemetry.aperture_map_status = (int32_t)status;
        goto Exit;
    }
    AppleDartSetStage(context, APPLE_DART_STAGE_APERTURE_MAPPED);

    DART_LOG(DPFLTR_INFO_LEVEL,
             "discovered page-table carveout at 0x%llx (ACPI-method-assigned, "
             "not hardcoded)\n",
             (unsigned long long)context->AcpiPlan.reservation_base);
    status = AppleDartMapResource(&context->PageTables,
                                  context->AcpiPlan.reservation_base,
                                  context->AcpiPlan.reservation_size);
    if (!NT_SUCCESS(status)) {
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "could not map the page-table carveout 0x%llx/+0x%llx: "
                 "0x%08lx. It is firmware-reserved DRAM; a failure here means "
                 "PEI did not reserve it as EfiReservedMemoryType\n",
                 (unsigned long long)context->AcpiPlan.reservation_base,
                 (unsigned long long)context->AcpiPlan.reservation_size,
                 status);
        context->StartTelemetry.carveout_map_status = (int32_t)status;
        goto Exit;
    }
    AppleDartSetStage(context, APPLE_DART_STAGE_CARVEOUT_MAPPED);

    /*
     * Validate the self-describing wireless-handoff-ABI-v2 descriptor before
     * trusting anything else about the discovered carveout: signature,
     * version, every geometry field, both cross-checks against the
     * independently-discovered Dart/PageTables physical bases, and the L1/
     * MSI-L2/descriptor CRC32s. This is the actual discovery mechanism --
     * ACPI only proves an address and a length; this descriptor proves it is
     * the real m1n1 handoff.
     */
    {
        int handoffStatus = ntasi_dart_wireless_handoff_validate(
            (const uint8_t *)context->PageTables.Base,
            context->PageTables.Length,
            (uint64_t)context->PageTables.PhysicalBase.QuadPart,
            (uint64_t)context->Dart.PhysicalBase.QuadPart,
            &context->WirelessHandoffDescriptor);

        if (handoffStatus != NTASI_DART_WIRELESS_HANDOFF_OK) {
            /*
             * Call WirelessHandoffStatusText() as its own statement, not as
             * a DART_LOG() argument: KdPrintEx() (and therefore DART_LOG())
             * expands to nothing at all -- not even a no-op -- when DBG is
             * undefined (free/retail builds), which would otherwise make
             * this the only reference to the function and fail /W4 /WX with
             * -Wunused-function in exactly those builds.
             */
            PCSTR reason = WirelessHandoffStatusText(handoffStatus);

            UNREFERENCED_PARAMETER(reason);
            DART_LOG(DPFLTR_ERROR_LEVEL,
                     "wireless handoff ABI v2 descriptor rejected: %s "
                     "(status=%d)\n",
                     reason, handoffStatus);
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            context->StartTelemetry.handoff_core_status =
                (int32_t)handoffStatus;
            goto Exit;
        }
        context->WirelessHandoffReady = TRUE;
        DART_LOG(DPFLTR_INFO_LEVEL,
                 "wireless handoff ABI v2 descriptor validated: L1=%08lx "
                 "MSI-L2=%08lx DART=%08lx\n",
                 (ULONG)context->WirelessHandoffDescriptor.l1_physical,
                 (ULONG)context->WirelessHandoffDescriptor.msi_l2_physical,
                 (ULONG)context->WirelessHandoffDescriptor.dart_base);
    }
    AppleDartSetStage(context, APPLE_DART_STAGE_HANDOFF_VALIDATED);

    {
        struct ntasi_dart_t8110_io io = {0};
        int domainStatus;
        int tableStatus;
        uint64_t discoveredCarveoutBase =
            (uint64_t)context->PageTables.PhysicalBase.QuadPart;

        io.context = context;
        io.read32 = AppleDartRead32;
        domainStatus = ntasi_dart_t8110_domain_validate_inherited(
            &context->InheritedDomain,
            &io,
            discoveredCarveoutBase);
        tableStatus = ntasi_dart_runtime_validate_inherited_deny_all(
            (const uint64_t *)context->PageTables.Base,
            (size_t)NTASI_DART_PAGE_SIZE * 3u,
            discoveredCarveoutBase);
        if (domainStatus != NTASI_DART_T8110_DOMAIN_OK ||
            tableStatus != NTASI_DART_RUNTIME_OK) {
            DART_LOG(DPFLTR_ERROR_LEVEL,
                     "inherited SID-1 validation failed domain=%d tables=%d\n",
                     domainStatus, tableStatus);
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            context->StartTelemetry.domain_core_status = (int32_t)domainStatus;
            context->StartTelemetry.table_core_status = (int32_t)tableStatus;
            goto Exit;
        }
        context->StartTelemetry.domain_core_status = (int32_t)domainStatus;
        context->StartTelemetry.table_core_status = (int32_t)tableStatus;
    }
    AppleDartSetStage(context, APPLE_DART_STAGE_INHERITED_DOMAIN);

    context->DartParams = &ntasi_dart_params_t8110;
    context->InventoryReady = TRUE;
    context->InheritedDomainReady = TRUE;
    DART_LOG(DPFLTR_INFO_LEVEL,
             "%s",
             "stage=prepare-hardware inventory-ready: J414s PCIe0 T8110 "
             "DART and exact inherited SID-1 deny-all domain validated "
             "read-only\n");

    /*
     * Only now -- after the descriptor, both page CRCs, the deny-all table
     * shape and the live TCR/TTBR have all validated against a still-pristine
     * carveout -- does the provider become usable. This is the point of no
     * return for the one-shot validation gate: from here the L1 page no longer
     * matches the descriptor's l1_crc32, which is why ReleaseHardware must
     * restore it (see AppleDartClientServer.h).
     */
    status = AppleDartClientServerStart(
        &context->ClientServer, (volatile ULONG *)context->Dart.Base,
        context->Dart.Length, context->PageTables.Base,
        context->PageTables.Length,
        (uint64_t)context->PageTables.PhysicalBase.QuadPart);
    if (!NT_SUCCESS(status)) {
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "DART client provider could not be armed (0x%08lx); the "
                 "inherited domain is validated but no client can map DMA\n",
                 status);
        context->StartTelemetry.provider_status = (int32_t)status;
        goto Exit;
    }
    AppleDartSetStage(context, APPLE_DART_STAGE_PROVIDER_ARMED);

    context->HardwareReady = TRUE;
    DART_LOG(DPFLTR_INFO_LEVEL, "%s",
             "stage=prepare-hardware provider-ready: SID-1 client window is "
             "open for AppleBcmWifi/AppleBcmBluetooth mappings\n");
    /*
     * Publish the whole client-visible ABI on one grepable line. Every value
     * here is something an endpoint driver will be told at ACQUIRE and will
     * then cross-check against its own compiled constants; printing them at
     * the provider end means a disagreement can be read off two log lines
     * instead of being inferred from a refused acquire. The doorbell IOVA in
     * particular has to equal the MsiAddress the HAL extension publishes, or
     * every message-signaled interrupt from either radio faults in this DART.
     */
    DART_LOG(DPFLTR_INFO_LEVEL,
             "stage=prepare-hardware client-abi: version=%u sid=%u "
             "granule=%lu KiB pa-width=%u msi-doorbell-iova=0x%llx "
             "wifi(rid 0x%x)=[0x%llx,+0x%llx) bt(rid 0x%x)=[0x%llx,+0x%llx)\n",
             NTASI_DART_CLIENT_ABI_VERSION, NTASI_DART_WIRELESS_SID,
             (ULONG)(NTASI_DART_CLIENT_PAGE_SIZE / 1024u),
             NTASI_DART_CLIENT_PA_WIDTH,
             (unsigned long long)NTASI_DART_MSI_DOORBELL_IOVA,
             NTASI_DART_WIRELESS_WIFI_RID,
             (unsigned long long)NTASI_DART_WIRELESS_WIFI_BASE,
             (unsigned long long)NTASI_DART_WIRELESS_WIFI_LENGTH,
             NTASI_DART_WIRELESS_BLUETOOTH_RID,
             (unsigned long long)NTASI_DART_WIRELESS_BLUETOOTH_BASE,
             (unsigned long long)NTASI_DART_WIRELESS_BLUETOOTH_LENGTH);
    status = STATUS_SUCCESS;

Exit:
    if (!NT_SUCCESS(status)) {
        (VOID)AppleDartClientServerStop(&context->ClientServer);
        context->InventoryReady = FALSE;
        context->InheritedDomainReady = FALSE;
        context->WirelessHandoffReady = FALSE;
        context->HardwareReady = FALSE;
        context->DartParams = NULL;
        RtlZeroMemory(&context->WirelessHandoffDescriptor,
                      sizeof(context->WirelessHandoffDescriptor));
        AppleDartUnmapResource(&context->Dart);
        AppleDartUnmapResource(&context->PageTables);
    } else {
        context->StartTelemetry.stage = APPLE_DART_STAGE_COMPLETE;
    }
    /*
     * One flushed write, on both the success and the failure path. This is the
     * only record that survives the boot, so it must land before the devnode's
     * problem code is all anyone can see.
     */
    context->StartTelemetry.terminal_status = (int32_t)status;
    AppleDartPublishTelemetry(context, TRUE);
    return status;
}

static VOID
AppleDartEnsureHardwareRestored(PVOID Context)
{
    PAPPLE_DART_DEVICE_CONTEXT context = (PAPPLE_DART_DEVICE_CONTEXT)Context;
    struct ntasi_dart_t8110_io io = { 0 };
    enum ntasi_dart_variant variant;
    ntasi_dart_write_permitted_fn permit;
    int restored = 0;
    int rc;

    if (context == NULL || !context->HardwareReady ||
        context->Dart.Base == NULL ||
        context->PageTables.PhysicalBase.QuadPart == 0) {
        return;
    }

    variant = (context->DartParams == &ntasi_dart_params_t8020 ||
               context->DartParams == &ntasi_dart_params_t6000)
                  ? NTASI_DART_VARIANT_T8020
                  : NTASI_DART_VARIANT_T8110;
    permit = (variant == NTASI_DART_VARIANT_T8110)
                 ? AppleDartResumeT8110WriteIsPermitted
                 : NULL;

    io.context = context;
    io.read32 = AppleDartRead32;
    io.write32 = AppleDartWrite32;
    io.barrier = AppleDartBarrier;

    rc = ntasi_dart_resume_restore(
        variant,
        &io,
        NTASI_DART_WIRELESS_SID,
        (uint64_t)context->PageTables.PhysicalBase.QuadPart,
        1000u,
        permit,
        &restored);
    if (rc != NTASI_DART_T8110_DOMAIN_OK) {
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "S4/D3 restore: variant=%u SID-%u failed rc=%d\n",
                 (ULONG)variant, NTASI_DART_WIRELESS_SID, rc);
    } else if (restored != 0) {
        DART_LOG(DPFLTR_INFO_LEVEL,
                 "S4/D3 restore: restored variant=%u SID-%u L1=0x%llx\n",
                 (ULONG)variant, NTASI_DART_WIRELESS_SID,
                 (unsigned long long)context->PageTables.PhysicalBase.QuadPart);
    }
}

NTSTATUS
AppleDartEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_DART_DEVICE_CONTEXT context = AppleDartGetContext(Device);

    /* On S4 hibernate / cold D3 resume, hardware DART registers reset to 0 and
     * m1n1 re-initializes the carved-out L1[16]/ClientL2 pages. Route through
     * AppleDartClientServerRestoreL1 so DART MMIO and L1/L2 recovery are
     * serialized under Server->Lock against concurrent PCIe client IOCTLs. */
    if (PreviousState == WdfPowerDeviceD3 && context != NULL &&
        context->HardwareReady) {
        if (context->ClientServer.Ready) {
            (VOID)AppleDartClientServerRestoreL1(&context->ClientServer);
        } else {
            AppleDartEnsureHardwareRestored(context);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AppleDartEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_DART_DEVICE_CONTEXT context = AppleDartGetContext(Device);
    NTSTATUS restoreStatus;

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    /*
     * Retract every client mapping, clear L1[16], flush SID 1, and prove the
     * carveout is bit-identical to the inherited handoff again -- otherwise the
     * next PrepareHardware would reject its own leftovers as a corrupt m1n1
     * publish. This must happen while the mappings are still valid, so it comes
     * before the unmap below.
     */
    restoreStatus = AppleDartClientServerStop(&context->ClientServer);
    if (!NT_SUCCESS(restoreStatus)) {
        DART_LOG(DPFLTR_ERROR_LEVEL,
                 "release-hardware could not restore the pristine carveout "
                 "(0x%08lx); a subsequent start will fail its handoff "
                 "validation and this driver is the cause\n",
                 restoreStatus);
    }

    context->InventoryReady = FALSE;
    context->InheritedDomainReady = FALSE;
    context->WirelessHandoffReady = FALSE;
    context->HardwareReady = FALSE;
    context->DartParams = NULL;
    RtlZeroMemory(&context->WirelessHandoffDescriptor,
                  sizeof(context->WirelessHandoffDescriptor));
    AppleDartUnmapResource(&context->Dart);
    AppleDartUnmapResource(&context->PageTables);
    return STATUS_SUCCESS;
}
