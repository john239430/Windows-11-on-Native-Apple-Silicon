/* SPDX-License-Identifier: MIT */
#include "AppleBcmBluetooth.h"
#include "AppleBcmBtHfpAcx.h"
#include "../../common/adt/AppleAdtCore.h"

#if defined(_M_ARM64) || defined(__aarch64__)
#include <intrin.h>
#endif
#include <string.h>

#define BT_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level), "AppleBcmBluetooth: "       \
               _format, __VA_ARGS__))

#define APPLE_BCM_BT_POOL_TAG 'tbcA' /* "Acbt" */

/*
 * The BAR0 host-window, BAR2 RTI-window and DMA-mask constants used to be
 * re-#defined here, identically to AppleBcmBluetooth.h. Two spellings of one
 * register offset is the same hazard this file's new access choke point exists
 * to remove -- the day they diverge, one of them addresses nothing. The header
 * is the single definition; these duplicates are gone.
 */

/* {C3A2E9F4-...} owned by AppleBcmBluetoothDart.c; PCI config-space access
 * uses the well-known, unchanged-since-NT GUID_BUS_INTERFACE_STANDARD
 * ({496B8280-6F25-11D0-BEAF-08002BE2092F}, wdmguid.h). It is declared here
 * rather than pulled from wdmguid.h because that header is not part of this
 * project's stripped WDK include shim; the value was verified against two
 * independent public mirrors of the Windows SDK header rather than typed
 * from memory (see AppleBcmBluetooth.c history/commit message). A wrong
 * value here fails closed: WdfFdoQueryForInterface simply returns failure
 * and physical bring-up stops with a logged reason, so getting it wrong is
 * inert, not dangerous.
 */
static const GUID AppleBcmBtGuidBusInterfaceStandard = {
    0x496b8280, 0x6f25, 0x11d0,
    { 0xbe, 0xaf, 0x08, 0x00, 0x2b, 0xe2, 0x09, 0x2f }
};

static BOOLEAN
AppleBcmBtReadLiveAdtBoardType(CHAR *BoardTypeOut, SIZE_T BoardTypeOutSize)
{
    if (BoardTypeOut == NULL || BoardTypeOutSize == 0)
        return FALSE;
    BoardTypeOut[0] = '\0';
#if defined(_M_ARM64) || defined(__aarch64__)
    {
        PHYSICAL_ADDRESS adtPhys;
        uint64_t mmfr0 = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
        uint64_t adtPa = AppleAdtAuraEl2PaFromMmfr0(mmfr0);
        const uint8_t *probe;
        const uint8_t *full;
        uint32_t chipId;
        uint32_t mapBytes;
        APPLE_ADT_WIRELESS_IDENTITY id;
        int found;

        adtPhys.QuadPart = (LONGLONG)adtPa;
        probe = (const uint8_t *)MmMapIoSpaceEx(adtPhys, APPLE_ADT_PROBE_BYTES,
                                                PAGE_READONLY);
        if (probe == NULL)
            return FALSE;
        chipId = AppleAdtDetectChipId(probe, APPLE_ADT_PROBE_BYTES);
        MmUnmapIoSpace((PVOID)probe, APPLE_ADT_PROBE_BYTES);
        if (chipId == 0u)
            return FALSE;

        mapBytes = AppleAdtMapBytesForChip(chipId);
        full = (const uint8_t *)MmMapIoSpaceEx(adtPhys, mapBytes, PAGE_READONLY);
        if (full == NULL)
            return FALSE;
        found = AppleAdtQueryWirelessIdentity(full, mapBytes, &id);
        MmUnmapIoSpace((PVOID)full, mapBytes);
        if (!found || !id.BoardValid)
            return FALSE;

        {
            size_t len = strlen(id.BoardType);
            if (len >= BoardTypeOutSize)
                len = BoardTypeOutSize - 1u;
            RtlCopyMemory(BoardTypeOut, id.BoardType, len);
            BoardTypeOut[len] = '\0';
            return len > 0u;
        }
    }
#else
    return FALSE;
#endif
}

static NTSTATUS AppleBcmBtPrepareHardwareSynthetic(
    PAPPLE_BCM_BT_DEVICE_CONTEXT Context, WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated);
static NTSTATUS AppleBcmBtPrepareHardwarePhysical(
    PAPPLE_BCM_BT_DEVICE_CONTEXT Context, WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated);
static NTSTATUS AppleBcmBtSetupHciRings(PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
static VOID AppleBcmBtSetupExtendedRings(PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
/*
 * SuppressPublish also distinguishes the completion contract. TRUE identifies
 * this driver's OWN commands: wait synchronously and consume the reply because
 * BthPort never issued the command. FALSE identifies BthMini's commands:
 * complete as soon as the transport accepts the frame, then publish the
 * controller's eventual Command Complete/Status through READ_HCI.
 */
static NTSTATUS AppleBcmBtSendHciCommand(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                                         const UCHAR *Command,
                                         ULONG CommandLength, UCHAR *Event,
                                         PULONG EventLength,
                                         BOOLEAN SuppressPublish);
static NTSTATUS AppleBcmBtCreateChild(PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
static VOID AppleBcmBtStartPollTimer(PAPPLE_BCM_BT_DEVICE_CONTEXT Context);
/* Defined below the config-window helpers; used by the warm-start quiesce,
 * which has to sit next to the probe that decides to call it. */
static VOID AppleBcmBtStallMs(ULONG Milliseconds);

/*
 * The telemetry record's DART-step codes are a MIRROR of the shared client
 * contract's enum, not a second opinion about it. They are mirrored because
 * the portable telemetry header must stay free of the WDF-side client header
 * and because the offline layout generator parses only this driver's own
 * directory for enumerator names -- but a mirror that can drift is worse than
 * no mirror at all, since a stale name on a persisted record is a confident
 * lie. This is the only translation unit that sees both definitions, so it is
 * where they are pinned together.
 */
_Static_assert((int)AppleBcmBtDartStepNotAttempted ==
                   (int)NTASI_DART_CLIENT_STEP_NOT_ATTEMPTED,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepTargetCreateFailed ==
                   (int)NTASI_DART_CLIENT_STEP_TARGET_CREATE_FAILED,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepInterfaceAbsent ==
                   (int)NTASI_DART_CLIENT_STEP_INTERFACE_ABSENT,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepArrivalTimeout ==
                   (int)NTASI_DART_CLIENT_STEP_ARRIVAL_TIMEOUT,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepTargetOpenFailed ==
                   (int)NTASI_DART_CLIENT_STEP_TARGET_OPEN_FAILED,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepTargetOpen ==
                   (int)NTASI_DART_CLIENT_STEP_TARGET_OPEN,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepAcquireTransportFailed ==
                   (int)NTASI_DART_CLIENT_STEP_ACQUIRE_TRANSPORT_FAILED,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepAcquireShortReply ==
                   (int)NTASI_DART_CLIENT_STEP_ACQUIRE_SHORT_REPLY,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepAcquireMalformedReply ==
                   (int)NTASI_DART_CLIENT_STEP_ACQUIRE_MALFORMED_REPLY,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepAcquireRefused ==
                   (int)NTASI_DART_CLIENT_STEP_ACQUIRE_REFUSED,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepGeometryMismatch ==
                   (int)NTASI_DART_CLIENT_STEP_GEOMETRY_MISMATCH,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepAcquired ==
                   (int)NTASI_DART_CLIENT_STEP_ACQUIRED,
               "DART step mirror drifted");
_Static_assert((int)AppleBcmBtDartStepAcquired ==
                   (int)NTASI_DART_CLIENT_STEP_MAX,
               "a DART step was appended to the contract but not to the "
               "telemetry mirror");

/*
 * THE BTHX CONTRACT, PINNED TO THE REAL HEADER.
 *
 * AppleBcmBluetoothCore.h reconstructs the five IOCTL_BTHX_* codes and the
 * four buffer sizes arithmetically, so a host test can assert the exact values
 * this binary compares against without ntddk.h. This translation unit is the
 * only one that sees both the reconstruction and bthxddi.h, so it is where
 * they are pinned together. A drift here is a build failure, not five requests
 * that silently classify as Unknown and get refused with the same
 * STATUS_INVALID_DEVICE_REQUEST this change exists to eliminate.
 */
_Static_assert(APPLE_BCM_BT_IOCTL_BTHX_GET_VERSION == IOCTL_BTHX_GET_VERSION,
               "reconstructed IOCTL_BTHX_GET_VERSION disagrees with bthxddi.h");
_Static_assert(APPLE_BCM_BT_IOCTL_BTHX_SET_VERSION == IOCTL_BTHX_SET_VERSION,
               "reconstructed IOCTL_BTHX_SET_VERSION disagrees with bthxddi.h");
_Static_assert(APPLE_BCM_BT_IOCTL_BTHX_QUERY_CAPABILITIES ==
                   IOCTL_BTHX_QUERY_CAPABILITIES,
               "reconstructed IOCTL_BTHX_QUERY_CAPABILITIES disagrees with "
               "bthxddi.h");
_Static_assert(APPLE_BCM_BT_IOCTL_BTHX_WRITE_HCI == IOCTL_BTHX_WRITE_HCI,
               "reconstructed IOCTL_BTHX_WRITE_HCI disagrees with bthxddi.h");
_Static_assert(APPLE_BCM_BT_IOCTL_BTHX_READ_HCI == IOCTL_BTHX_READ_HCI,
               "reconstructed IOCTL_BTHX_READ_HCI disagrees with bthxddi.h");
_Static_assert(APPLE_BCM_BT_BTHX_VERSION_SIZE == sizeof(BTHX_VERSION),
               "BTHX_VERSION size mirror drifted");
_Static_assert(APPLE_BCM_BT_BTHX_CAPABILITIES_SIZE == sizeof(BTHX_CAPABILITIES),
               "BTHX_CAPABILITIES size mirror drifted");
_Static_assert(APPLE_BCM_BT_BTHX_PACKET_TYPE_SIZE ==
                   sizeof(BTHX_HCI_PACKET_TYPE),
               "BTHX_HCI_PACKET_TYPE size mirror drifted");
_Static_assert(APPLE_BCM_BT_BTHX_WRITE_RESULT_SIZE == sizeof(ULONG),
               "IOCTL_BTHX_WRITE_HCI result size mirror drifted");
_Static_assert(APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE ==
                   FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data),
               "BTHX_HCI_READ_WRITE_CONTEXT header size mirror drifted");
_Static_assert(APPLE_BCM_BT_BTHX_DDI_VERSION_1 == BTHX_DDI_VERSION_1,
               "BTHX DDI version mirror drifted");
_Static_assert((int)APPLE_BCM_BT_HCI_PACKET_COMMAND == (int)HciPacketCommand,
               "BTHX_HCI_PACKET_TYPE command mirror drifted");
_Static_assert((int)APPLE_BCM_BT_HCI_PACKET_ACL_DATA == (int)HciPacketAclData,
               "BTHX_HCI_PACKET_TYPE ACL mirror drifted");
_Static_assert((int)APPLE_BCM_BT_HCI_PACKET_EVENT == (int)HciPacketEvent,
               "BTHX_HCI_PACKET_TYPE event mirror drifted");

/*
 * The latency histogram's depth, pinned. AppleBcmBluetoothTelemetry.h is
 * standalone and mirrors the count Core.h owns; a drift would silently write
 * the wrong number of buckets into the record, which is the one failure a
 * histogram cannot survive.
 */
_Static_assert(APPLE_BCM_BT_LATENCY_BUCKETS ==
                   APPLE_BCM_BT_TELEMETRY_LATENCY_BUCKETS,
               "latency bucket count mirror drifted");

/* The BTHX request enum and its telemetry mirror, pinned. */
_Static_assert((int)AppleBcmBtBthxRequestUnknown ==
                   (int)AppleBcmBtTelemetryBthxUnknown,
               "BTHX request mirror drifted");
_Static_assert((int)AppleBcmBtBthxRequestGetVersion ==
                   (int)AppleBcmBtTelemetryBthxGetVersion,
               "BTHX request mirror drifted");
_Static_assert((int)AppleBcmBtBthxRequestSetVersion ==
                   (int)AppleBcmBtTelemetryBthxSetVersion,
               "BTHX request mirror drifted");
_Static_assert((int)AppleBcmBtBthxRequestQueryCapabilities ==
                   (int)AppleBcmBtTelemetryBthxQueryCapabilities,
               "BTHX request mirror drifted");
_Static_assert((int)AppleBcmBtBthxRequestWriteHci ==
                   (int)AppleBcmBtTelemetryBthxWriteHci,
               "BTHX request mirror drifted");
_Static_assert((int)AppleBcmBtBthxRequestReadHci ==
                   (int)AppleBcmBtTelemetryBthxReadHci,
               "BTHX request mirror drifted");

/*
 * The capability-gate verdict and its telemetry mirror, pinned, plus the one
 * gate constant that bthxddi.h itself names.
 *
 * APPLE_BCM_BT_BTHMINI_SCO_SUPPORT is a value read out of bthmini.sys, not a
 * value taken from the header -- but the header defines the enumerator it must
 * equal, so the two derivations are independent and a disagreement is a build
 * failure. The other two (259 and 1) have no header to check against and are
 * covered by the host tests instead.
 */
_Static_assert((int)AppleBcmBtBthxCapsGateOk ==
                   (int)AppleBcmBtTelemetryCapsGateOk,
               "BTHX capability-gate mirror drifted");
_Static_assert((int)AppleBcmBtBthxCapsGateAclTransferInTooSmall ==
                   (int)AppleBcmBtTelemetryCapsGateAclTransferInTooSmall,
               "BTHX capability-gate mirror drifted");
_Static_assert((int)AppleBcmBtBthxCapsGateScoSupportNotBypass ==
                   (int)AppleBcmBtTelemetryCapsGateScoSupportNotBypass,
               "BTHX capability-gate mirror drifted");
_Static_assert((int)AppleBcmBtBthxCapsGateScoChannelsNotOne ==
                   (int)AppleBcmBtTelemetryCapsGateScoChannelsNotOne,
               "BTHX capability-gate mirror drifted");
_Static_assert((int)APPLE_BCM_BT_BTHMINI_SCO_SUPPORT ==
                   (int)ScoSupportHCIBypass,
               "the SCO support value bthmini demands is not "
               "ScoSupportHCIBypass");
_Static_assert(APPLE_BCM_BT_BTHX_CAPS_GATE_ACL_BIT ==
                   APPLE_BCM_BT_TELEMETRY_CAPS_GATE_ACL_BIT,
               "BTHX capability-gate bit mirror drifted");
_Static_assert(APPLE_BCM_BT_BTHX_CAPS_GATE_SCO_BIT ==
                   APPLE_BCM_BT_TELEMETRY_CAPS_GATE_SCO_BIT,
               "BTHX capability-gate bit mirror drifted");
_Static_assert(APPLE_BCM_BT_BTHX_CAPS_GATE_CHANNELS_BIT ==
                   APPLE_BCM_BT_TELEMETRY_CAPS_GATE_CHANNELS_BIT,
               "BTHX capability-gate bit mirror drifted");

/*
 * The BAR identity and refusal-reason mirrors. The record stores the aperture
 * BIASED BY ONE so that 0 can mean "nothing was refused"; these assertions pin
 * the bias itself, not just the values, because an off-by-one here would
 * mislabel every refused BAR0 access as a BAR2 one in a record whose entire
 * purpose is attribution.
 */
_Static_assert((int)AppleBcmBtBar0 + 1 == (int)AppleBcmBtTelemetryBar0,
               "the BAR identity bias drifted");
_Static_assert((int)AppleBcmBtBar2 + 1 == (int)AppleBcmBtTelemetryBar2,
               "the BAR identity bias drifted");
_Static_assert((int)AppleBcmBtBarRefusalNone ==
                   (int)AppleBcmBtTelemetryBarRefusalNone,
               "BAR refusal-reason mirror drifted");
_Static_assert((int)AppleBcmBtBarRefusalNotMapped ==
                   (int)AppleBcmBtTelemetryBarRefusalNotMapped,
               "BAR refusal-reason mirror drifted");
_Static_assert((int)AppleBcmBtBarRefusalOutOfAperture ==
                   (int)AppleBcmBtTelemetryBarRefusalOutOfAperture,
               "BAR refusal-reason mirror drifted");
_Static_assert((int)AppleBcmBtBarRefusalWindowNotProgrammed ==
                   (int)AppleBcmBtTelemetryBarRefusalWindowNotProgrammed,
               "BAR refusal-reason mirror drifted");

/*
 * The start-path mirror, and the two firmware-alive values the classifier is
 * built on. Core.h restates 2/2 so the classifier can be host-tested without
 * ntddk.h; this is the only translation unit that sees both spellings, so it
 * is where a drift becomes a build failure rather than a warm device
 * classified as cold and reset while it is still mastering the bus.
 */
_Static_assert((int)AppleBcmBtStartPathNotProbed ==
                   (int)AppleBcmBtTelemetryStartPathNotProbed,
               "start-path mirror drifted");
_Static_assert((int)AppleBcmBtStartPathCold ==
                   (int)AppleBcmBtTelemetryStartPathCold,
               "start-path mirror drifted");
_Static_assert((int)AppleBcmBtStartPathWarmRunning ==
                   (int)AppleBcmBtTelemetryStartPathWarmRunning,
               "start-path mirror drifted");
_Static_assert((int)AppleBcmBtStartPathWarmUnconfirmed ==
                   (int)AppleBcmBtTelemetryStartPathWarmUnconfirmed,
               "start-path mirror drifted");
_Static_assert(APPLE_BCM_BT_CORE_BOOTSTAGE_BOOTED ==
                   APPLE_BCM_BT_BOOTSTAGE_BOOTED,
               "the host-testable bootstage value drifted from the driver's");
_Static_assert(APPLE_BCM_BT_CORE_RTI_STATE_TWO == APPLE_BCM_BT_RTI_STATE_TWO,
               "the host-testable RTI state value drifted from the driver's");
/* The window mask must have exactly one bit per dword the probe compares. */
_Static_assert(APPLE_BCM_BT_CONFIG_WINDOW_ALL ==
                   (1u << APPLE_BCM_BT_CONFIG_WINDOW_COUNT) - 1u,
               "the vendor config window mask does not match its count");

/*
 * The capability this driver declares must equal the capacity it can deliver.
 * BthMini sizes its IOCTL_BTHX_READ_HCI output buffer from
 * MaxAclTransferInSize; an inbound frame larger than that is completed
 * STATUS_BUFFER_TOO_SMALL and the read is lost.
 */
_Static_assert(APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE ==
                   sizeof(((APPLE_BCM_BT_INBOUND_FRAME *)0)->Data),
               "the declared MaxAclTransferInSize is not the inbound frame "
               "capacity");

/* ------------------------------------------------------------------ *
 * Telemetry
 * ------------------------------------------------------------------ */

/*
 * AddDevice-phase breadcrumb. See enum APPLE_BCM_BT_ADD_DEVICE_STEP in
 * AppleBcmBluetoothTelemetry.h for why this exists as a separate, decoder-free
 * record and what each value rules out.
 *
 * Deliberately uses WdfDriverOpenParametersRegistryKey rather than
 * WdfDeviceOpenRegistryKey: that one needs a WDFDEVICE, and the whole point of
 * this breadcrumb is to be writable at moments when no WDFDEVICE exists yet --
 * from DriverEntry, and from the first line of EvtDeviceAdd before
 * WdfDeviceCreate has been called. The same API is already used by
 * AppleBcmWifi, AppleKbdBacklight, AppleMtpHid and AppleSerial, all of which
 * start correctly on this machine, so the mechanism is proven here rather than
 * assumed.
 *
 * Every failure is logged and none is fatal: a driver must not refuse to start
 * because its diagnostics could not be written.
 */
static LONG AppleBcmBtAddDeviceCount = 0;

static VOID
AppleBcmBtRecordAddDeviceStep(enum APPLE_BCM_BT_ADD_DEVICE_STEP Step,
                              NTSTATUS Status)
{
    DECLARE_CONST_UNICODE_STRING(stepName, L"AppleBcmBluetoothAddDeviceStep");
    DECLARE_CONST_UNICODE_STRING(statusName,
                                 L"AppleBcmBluetoothAddDeviceStatus");
    DECLARE_CONST_UNICODE_STRING(countName, L"AppleBcmBluetoothAddDeviceCount");
    WDFKEY key;
    NTSTATUS open;

    open = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_SET_VALUE,
                                              WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(open)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "add-device breadcrumb not written: cannot open the service "
              "Parameters key (0x%08lx)\n",
              open);
        return;
    }
    (VOID)WdfRegistryAssignULong(key, &stepName, (ULONG)Step);
    (VOID)WdfRegistryAssignULong(key, &statusName, (ULONG)Status);
    (VOID)WdfRegistryAssignULong(key, &countName,
                                 (ULONG)AppleBcmBtAddDeviceCount);
    WdfRegistryClose(key);
}

/*
 * THE ONE STATUS EVERY REFUSED MMIO ACCESS TURNS INTO.
 *
 * STATUS_DEVICE_NOT_READY (0xC00000A3) rather than the assorted
 * STATUS_DEVICE_CONFIGURATION_ERROR these paths used to return ad hoc,
 * because the sibling transport already refuses with this exact number
 * (AppleBcmWifi 0.24.0.0) and that refusal was measured to cost nothing: the
 * driver declined, the machine stayed up and answered a ping, and the record
 * was still published. One recognisable number across both drivers means an
 * operator reading a problem status does not have to know which of the two
 * produced it -- and it is distinct from every status this driver returns for
 * a decision it made about the DEVICE rather than about its own apertures.
 *
 * Defined here, above AppleBcmBtPersistTelemetry, because the persist path
 * stamps it into the record.
 */
static NTSTATUS
AppleBcmBtBarRefusalStatus(VOID)
{
    return STATUS_DEVICE_NOT_READY;
}

VOID
AppleBcmBtPersistTelemetry(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"StartTelemetry");
    WDFKEY key;
    NTSTATUS status;

    /*
     * THE IRQL GATE COMES FIRST -- BEFORE A SINGLE BYTE OF THE RECORD IS
     * TOUCHED.
     *
     * It used to sit further down, after the fold-in below and after
     * AppleBcmBtTelemetryValidate. That was wrong twice over:
     *
     *   1. Context->Telemetry is a 200-byte struct with NO lock. Callers that
     *      reach here at DISPATCH_LEVEL -- AppleBcmBtRecordRefusedAccess from
     *      the DPC (and, worse, from inside AppleBcmBtDrainCompletionRings
     *      with InterruptLock HELD), and the child PDO's queue, which the
     *      reference transport documents as DISPATCH-capable -- would still
     *      have performed the non-atomic read-modify-writes below while a
     *      PASSIVE_LEVEL thread was mid-update. The guard only ever protected
     *      the registry call, not the record.
     *   2. WdfRegistryAssignValue reads all 200 bytes, so a torn record could
     *      be persisted having passed validation a moment earlier.
     *
     * Returning here loses nothing: every fact below is stored in interlocked
     * context state, so the next PASSIVE_LEVEL persist carries all of it.
     *
     * This also removes the only path in this driver whose mechanism matches
     * the IRQL_NOT_LESS_OR_EQUAL seen in RtlpHpLfhSubsegmentCommitBlock: a
     * registry open commits paged-pool heap blocks, and
     * AppleBcmBtRecordRefusedAccess could reach WdfDeviceOpenRegistryKey from
     * a DPC. Nothing else in this driver or in AppleBcmCommon allocates from
     * paged pool at all.
     */
    if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
        BT_LOG(DPFLTR_WARNING_LEVEL, "%s",
               "telemetry persist skipped: called above PASSIVE_LEVEL. The "
               "record is NOT touched here -- every fact is held in "
               "interlocked context state and the next passive-level persist "
               "carries it\n");
        return;
    }

    /*
     * Fold in the facts that are counted OUTSIDE the record.
     *
     * The child devnode's lifecycle callbacks, the unrecognised-control-code
     * path and the refused-BAR-access path all run on a device, a queue or an
     * IRQL that can be concurrent with the parent's BTHX queue, so they bump
     * interlocked LONGs instead of writing the unlocked record directly. This
     * is the one place they are copied in -- on the thread that is about to
     * write it, now provably at PASSIVE_LEVEL.
     */
    AppleBcmBtTelemetrySetChildLifecycle(
        &Context->Telemetry,
        (uint32_t)InterlockedCompareExchange(&Context->ChildPrepareHardwareCount,
                                             0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->ChildD0EntryCount, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->ChildD0ExitCount, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->ChildReleaseHardwareCount,
                                             0, 0),
        (uint8_t)InterlockedCompareExchange(&Context->ChildLifecycleMask, 0, 0));
    Context->Telemetry.TransportDdiUnknownCount =
        (uint32_t)InterlockedCompareExchange(&Context->UnknownDdiCount, 0, 0);
    Context->Telemetry.TransportDdiUnknownCodeFirst =
        (uint32_t)InterlockedCompareExchange(&Context->UnknownDdiCodeFirst, 0,
                                             0);
    Context->Telemetry.TransportDdiUnknownCodeLast =
        (uint32_t)InterlockedCompareExchange(&Context->UnknownDdiCodeLast, 0, 0);
    Context->Telemetry.ChildForwardFailureCount =
        (uint32_t)InterlockedCompareExchange(&Context->ChildForwardFailureCount,
                                             0, 0);
    Context->Telemetry.ChildForwardFailureStatus =
        (uint32_t)InterlockedCompareExchange(
            &Context->ChildForwardFailureStatus, 0, 0);
    /*
     * The refused-MMIO latch. It is a terminal gate like any other, but it is
     * the only one that can be set from a DPC, so it is raised here rather than
     * written into the record at the refusal site. It never clears: an access
     * this driver refused once is a fact about the run, and a later successful
     * access does not make it untrue.
     */
    if (InterlockedCompareExchange(&Context->BarAccessRefused, 0, 0) != 0)
        AppleBcmBtTelemetrySetTerminalGate(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtTerminalGateBarAccessRefused);
    /*
     * ..and WHAT was refused. The gate above says only that something was;
     * that was the whole of this driver's contribution to attributing the
     * 2026-08-01 cold-boot external abort, and it was not enough.
     */
    AppleBcmBtTelemetrySetBarRefusal(
        &Context->Telemetry,
        (uint32_t)InterlockedCompareExchange(&Context->BarRefusedCount, 0, 0),
        (uint8_t)InterlockedCompareExchange(&Context->BarRefusedBar, 0, 0),
        (uint8_t)InterlockedCompareExchange(&Context->BarRefusedReason, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->BarRefusedOffset, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->BarRefusedLength, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->BarRefusedMappedLength,
                                             0, 0),
        (uint32_t)AppleBcmBtBarRefusalStatus());
    /*
     * ..and the HCI command flow, which is what turns "a command timed out"
     * into "opcode 0x%04x timed out". Every counter here is bumped from either
     * the BTHX queue or the DPC, so like everything else in this fold they are
     * interlocked and copied in on the persisting thread.
     */
    AppleBcmBtTelemetrySetHciCommandFlow(
        &Context->Telemetry,
        (uint32_t)InterlockedCompareExchange(&Context->HciCommandsWritten, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->HciCommandsCompleted, 0,
                                             0),
        (uint32_t)InterlockedCompareExchange(&Context->HciCommandTimeouts, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->HciEventDropCount, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->HciAclDropCount, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->HciNoReaderCount, 0, 0),
        (uint16_t)InterlockedCompareExchange(&Context->HciLastCommandOpcode, 0,
                                             0),
        (uint16_t)InterlockedCompareExchange(&Context->HciLastCompletedOpcode,
                                             0, 0),
        (uint16_t)(APPLE_BCM_BT_INBOUND_QUEUE_DEPTH - 1u));

    /*
     * ..and the v12 RUNTIME block, which is what makes this record describe a
     * SESSION rather than the end of a start. Everything here is an
     * interlocked context counter, copied in on the persisting thread exactly
     * like the block above.
     */
    AppleBcmBtTelemetrySetRuntime(
        &Context->Telemetry,
        (uint32_t)InterlockedCompareExchange(&Context->InterruptCount, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->SpuriousInterruptCount,
                                             0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->DrainFromDpc, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->DrainFromCommandPoll, 0,
                                             0),
        (uint32_t)InterlockedCompareExchange(&Context->DrainFromReadIoctl, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->DrainFromTimer, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->InboundEventsDelivered,
                                             0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->InboundAclDelivered, 0,
                                             0),
        (uint32_t)InterlockedCompareExchange(&Context->HciHostCommandsWritten,
                                             0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->HciReplyMismatchCount, 0,
                                             0),
        (uint32_t)InterlockedCompareExchange(
            &Context->MaxEventDeliveryLatencyUs, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->MaxCommandLatencyUs, 0,
                                             0),
        (uint16_t)InterlockedCompareExchange(&Context->HciLastMismatchOpcode, 0,
                                             0),
        /*
         * The opcode STILL OUTSTANDING as this record is written. Read under
         * InterruptLock is not possible here (this runs at PASSIVE with no
         * lock held and the field is a plain USHORT), but a torn read of a
         * 16-bit value on ARM64 does not occur, and a stale value is still the
         * right kind of answer: it names a command that was recently in
         * flight. Biased +1 like every other opcode in the record.
         */
        (uint16_t)(Context->CommandPending && Context->CommandPendingOpcode != 0
                       ? Context->CommandPendingOpcode + 1
                       : 0),
        (uint16_t)Context->PollIntervalMs,
        (uint16_t)InterlockedCompareExchange(&Context->EventQueueHighWater, 0,
                                             0),
        (uint16_t)InterlockedCompareExchange(&Context->AclQueueHighWater, 0, 0),
        Context->PolledFallbackUsed);
    AppleBcmBtTelemetrySetAclReceive(
        &Context->Telemetry,
        (uint32_t)InterlockedCompareExchange(&Context->AclFromMappedPoolCount,
                                             0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->MalformedCompletionCount,
                                             0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->TruncatedFrameCount, 0,
                                             0),
        (uint16_t)InterlockedCompareExchange(&Context->MaxAclFrameLength, 0, 0),
        (uint16_t)InterlockedCompareExchange(&Context->MalformedCompletionRing,
                                             0, 0),
        (uint16_t)InterlockedCompareExchange(
            &Context->MalformedCompletionLength, 0, 0),
        /*
         * DYNAMIC since 0.20.0.0: 0 = no inbound ACL delivered yet, 1 = the
         * last delivered frame came from the mapped pool, 2 = from the
         * completion footer. Until 0.19.0.0 this was hard-coded 1 as a
         * "corrected build" marker, which baked in the assumption the mapped
         * pool is the only inbound ACL location -- the exact assumption the
         * 2026-08-03 DualSense session measured to be false (the BCM4388
         * delivers small frames in the completion footer, flags bit clear).
         * Records from 0.16.0.0-0.19.0.0 always read 1 here regardless of
         * what actually happened.
         */
        (uint8_t)InterlockedCompareExchange(&Context->AclPayloadSourceLast, 0,
                                            0));
    /*
     * ..and what the periodic poll cost. Ticks against SkippedIdle is the
     * whole answer to "is this timer expensive": a skipped tick took no lock,
     * raised no IRQL and wrote no device memory.
     */
    AppleBcmBtTelemetrySetPollCost(
        &Context->Telemetry,
        (uint32_t)InterlockedCompareExchange(&Context->PollTicks, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->DrainSkippedIdle, 0, 0),
        (uint16_t)Context->PollIdleIntervalMs, Context->PollTimerBackedOff);
    /*
     * ..and WHERE the events came from and WHAT they were. Everything above
     * describes a transport that can be perfectly healthy while the one UI
     * surface that scans is the only thing failing; this block is what
     * separates those histories on the next boot instead of the next guess.
     */
    AppleBcmBtTelemetrySetInboundSources(
        &Context->Telemetry,
        (uint32_t)InterlockedCompareExchange(&Context->ScoInboundFrames, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->ScoInboundDropped, 0,
                                             0),
        (uint32_t)InterlockedCompareExchange(&Context->EventPayloadMappedCount,
                                             0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->ExtendedInquiryResults,
                                             0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->LeMetaEvents, 0, 0),
        (uint8_t)InterlockedCompareExchange(&Context->EventLastCompletionFlags,
                                            0, 0),
        (uint8_t)InterlockedCompareExchange(
            &Context->EventLastCompletionRingBiased, 0, 0));
    {
        /*
         * ..and how long the STACK's commands took, which is a different
         * population from MaxCommandLatencyUs and had never been sampled.
         */
        uint32_t buckets[APPLE_BCM_BT_LATENCY_BUCKETS];
        ULONG index;

        for (index = 0; index < APPLE_BCM_BT_LATENCY_BUCKETS; index++)
            buckets[index] = (uint32_t)InterlockedCompareExchange(
                &Context->HostCommandLatencyBuckets[index], 0, 0);
        AppleBcmBtTelemetrySetHostCommandLatency(
            &Context->Telemetry,
            (uint32_t)InterlockedCompareExchange(
                &Context->HostCommandLatencySamples, 0, 0),
            (uint32_t)InterlockedCompareExchange(
                &Context->HostCommandLatencyMaxUs, 0, 0),
            (uint64_t)InterlockedCompareExchange64(
                &Context->HostCommandLatencySumUs, 0, 0),
            buckets,
            (uint32_t)InterlockedCompareExchange(
                &Context->HostCommandsUnmatched, 0, 0),
            (uint32_t)InterlockedCompareExchange(
                &Context->HostCommandSlotExhausted, 0, 0));
    }
    AppleBcmBtTelemetrySetLeExtAdv(
        &Context->Telemetry,
        (uint32_t)InterlockedCompareExchange(&Context->LeExtAdvReports, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->LeExtAdvPhyFixups, 0,
                                             0));
    /*
     * ..and the v15 block: the two remaining un-ported BCM4388 quirks
     * (hci_bcm4377.c:2520-2522), each a seen/stripped pair so the record can
     * separate "the reply never passed" from "the chip does not claim it",
     * plus the overflow-policy evidence for the drop-oldest event queue.
     */
    AppleBcmBtTelemetrySetFeatureMasking(
        &Context->Telemetry,
        (uint32_t)InterlockedCompareExchange(&Context->LeFeaturesReplies, 0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->LeCodedPhyStripped, 0,
                                             0),
        (uint32_t)InterlockedCompareExchange(&Context->LocalCommandsReplies, 0,
                                             0),
        (uint32_t)InterlockedCompareExchange(&Context->MwsSupportStripped, 0,
                                             0),
        (uint32_t)InterlockedCompareExchange(&Context->EventOldestEvicted, 0,
                                             0));
    /*
     * ..and the v17 click-visibility block. The opcode ring is copied under
     * InterruptLock because AppleBcmBtNoteHostCommandSent writes it there --
     * the same discipline the event trace uses below; everything else is the
     * usual interlocked copy-in.
     */
    {
        uint16_t opcodeRing[APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH];
        uint32_t opcodeCount;
        ULONG slot;

        WdfSpinLockAcquire(Context->InterruptLock);
        for (slot = 0; slot < APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH; slot++)
            opcodeRing[slot] = Context->HostOpcodeRing[slot];
        opcodeCount = Context->HostOpcodeRingCounter;
        WdfSpinLockRelease(Context->InterruptLock);

        AppleBcmBtTelemetrySetHostOpcodeRing(&Context->Telemetry, opcodeRing,
                                             opcodeCount);
    }
    AppleBcmBtTelemetrySetLeScanCommands(
        &Context->Telemetry,
        (uint32_t)InterlockedCompareExchange(&Context->LeExtScanParamCmds, 0,
                                             0),
        (uint32_t)InterlockedCompareExchange(&Context->LeExtScanEnableCmds, 0,
                                             0),
        (uint32_t)InterlockedCompareExchange(&Context->LeLegacyScanParamCmds,
                                             0, 0),
        (uint32_t)InterlockedCompareExchange(&Context->LeLegacyScanEnableCmds,
                                             0, 0),
        (uint16_t)InterlockedCompareExchange(
            &Context->LeScanLastCompletedOpcode, 0, 0),
        (uint8_t)InterlockedCompareExchange(
            &Context->LeScanLastCompletionStatus, 0, 0),
        (uint8_t)InterlockedCompareExchange(&Context->LeExtScanLastPhys, 0, 0),
        (uint8_t)InterlockedCompareExchange(&Context->LeScanLastEnable, 0, 0));
    AppleBcmBtTelemetrySetPersistConfig(&Context->Telemetry,
                                        Context->TelemetryPersistExplicit,
                                        Context->TelemetryPersistIntervalMs);
    {
        /*
         * The event trace, copied under InterruptLock because the drain writes
         * it from the DPC. Ordering is preserved by copying the ring verbatim
         * and carrying the count, so the offline reader applies the same
         * "newest at (count - 1) % depth" rule the record documents.
         */
        APPLE_BCM_BT_TELEMETRY_EVENT_TRACE snapshot[APPLE_BCM_BT_TRACE_DEPTH];
        ULONG traced;

        WdfSpinLockAcquire(Context->InterruptLock);
        RtlCopyMemory(snapshot, Context->TraceEntries, sizeof(snapshot));
        traced = Context->TraceCount;
        WdfSpinLockRelease(Context->InterruptLock);

        AppleBcmBtTelemetrySetEventTrace(&Context->Telemetry, snapshot,
                                         traced);
    }

    if (!AppleBcmBtTelemetryValidate(&Context->Telemetry)) {
        BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "telemetry record failed self-validation before write; not "
               "persisting a corrupt record\n");
        return;
    }

    /*
     * The driver's own software key (PLUGPLAY_REGKEY_DRIVER), never the
     * device hardware key. AppleDisplay's telemetry wrote to
     * PLUGPLAY_REGKEY_DEVICE and its write failures were silently
     * discarded (a bare `return;`), which cost hours before anyone noticed
     * the record never landed. Every failure branch below logs instead.
     */
    status = WdfDeviceOpenRegistryKey(Context->Device, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
               "failed to open driver software key for telemetry: 0x%x -- "
               "telemetry NOT persisted\n",
               status);
        return;
    }

    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    sizeof(Context->Telemetry),
                                    &Context->Telemetry);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
               "failed to write StartTelemetry value: 0x%x -- telemetry NOT "
               "persisted\n",
               status);
        return;
    }

    BT_LOG(DPFLTR_TRACE_LEVEL,
          "telemetry persisted: stage=%u status=0x%x seq=%u\n",
          Context->Telemetry.Stage, Context->Telemetry.LastStatus,
          Context->Telemetry.SequenceNumber);
    AppleBcmBtHfpAcxPersistDiag(Context);
}

/* ------------------------------------------------------------------ *
 * Common helpers (shared by synthetic and physical)
 * ------------------------------------------------------------------ */

static BOOLEAN
AppleBcmBtIsSyntheticTransport(WDFDEVICE Device)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"SyntheticTransport");
    WDFKEY key;
    ULONG value = 0;
    NTSTATUS status;

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return FALSE;
    status = WdfRegistryQueryULong(key, &valueName, &value);
    WdfRegistryClose(key);
    return NT_SUCCESS(status) && value == 1;
}

/* ------------------------------------------------------------------ *
 * MMIO: ONE CHOKE POINT, AND NOTHING GOES ROUND IT
 *
 * There used to be two three-line helpers here that took a bare
 * `PUCHAR Base, ULONG Offset` and issued READ_REGISTER_ULONG/
 * WRITE_REGISTER_ULONG immediately. Nothing they could see told them how long
 * the mapping was, so nothing bounded them; the only protection was the
 * up-front AppleBcmBtValidateBarCoverage gate, a hand-maintained high-water
 * mark that is correct only for as long as someone keeps it correct.
 *
 * That is not good enough here. An MMIO access the fabric does not decode does
 * not fail -- it takes a synchronous external abort that m1n1 traps, and the
 * WHOLE GUEST STOPS until someone power-cycles the machine. Three of those have
 * already been paid for on this platform. So the accessors now take the device
 * context, plan the access against the length recorded from the TRANSLATED
 * resource list, and refuse -- loudly, with a named telemetry code -- rather
 * than issue anything they cannot prove is inside the aperture.
 *
 * They return BOOLEAN, not the value, precisely so that "it was refused" cannot
 * be confused with "it read 0" or silently ignored at a call site.
 * ------------------------------------------------------------------ */

static VOID
AppleBcmBtRecordRefusedAccess(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                              PCSTR BarName, UCHAR Bar, UCHAR Reason,
                              ULONG MappedLength, ULONG Offset, ULONG Length)
{
    BT_LOG(DPFLTR_ERROR_LEVEL,
          "stage=bar-access REFUSED %hs+0x%lx (%lu byte(s)) reason=%hs against "
          "a mapped length of 0x%lx, status=0x%x. NO ACCESS WAS ISSUED. On this "
          "platform that access would have been an Unsupported Request and an "
          "unhandled synchronous external abort, which m1n1 traps and the guest "
          "never returns from -- a refusal here is strictly better than a "
          "machine that needs a physical power cycle\n",
          BarName, Offset, Length, AppleBcmBtBarRefusalName(Reason),
          MappedLength, AppleBcmBtBarRefusalStatus());
    /*
     * FIRST refusal wins, and it is stored as a set rather than as a boolean.
     *
     * The 2026-08-01 cold-boot abort (ESR 0x92000010, FAR 0x5c20f0408) could
     * not be attributed from this record, because all it could ever have said
     * was "something was refused" -- and in fact nothing here was refused at
     * all, which the record also could not say. The offset, the length, the
     * aperture it was measured against and the reason are now all present, so
     * the next abort is either matched to a refusal recorded here or excluded
     * from this driver on this driver's own evidence.
     *
     * InterlockedCompareExchange with an expected 0 makes the first writer the
     * only writer without a lock, which matters because this runs from the DPC
     * with InterruptLock held.
     */
    if (InterlockedIncrement(&Context->BarRefusedCount) == 1) {
        (VOID)InterlockedExchange(&Context->BarRefusedBar, (LONG)Bar + 1);
        (VOID)InterlockedExchange(&Context->BarRefusedReason, (LONG)Reason);
        (VOID)InterlockedExchange(&Context->BarRefusedOffset, (LONG)Offset);
        (VOID)InterlockedExchange(&Context->BarRefusedLength, (LONG)Length);
        (VOID)InterlockedExchange(&Context->BarRefusedMappedLength,
                                  (LONG)MappedLength);
    }
    /*
     * INTERLOCKED, NOT A DIRECT RECORD WRITE.
     *
     * This runs from the DPC -- and from inside AppleBcmBtDrainCompletionRings
     * with InterruptLock HELD -- as well as from every PASSIVE_LEVEL PnP-path
     * BAR access. Context->Telemetry has no lock, so writing the terminal gate
     * straight into it raced a PASSIVE_LEVEL thread mid-update, and the
     * subsequent persist read all 200 bytes while the DPC could still be
     * writing them. The flag is latched here and folded into the record by
     * AppleBcmBtPersistTelemetry, which is now provably at PASSIVE_LEVEL.
     */
    (VOID)InterlockedExchange(&Context->BarAccessRefused, 1);
    AppleBcmBtPersistTelemetry(Context);
}

/*
 * BAR0. Offset is the register offset directly -- BAR0 has no variant-relative
 * part.
 */
static BOOLEAN
AppleBcmBtBar0Plan(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Offset,
                   ULONG Length)
{
    if (InterlockedCompareExchange(&Context->BarGateClosed, 0, 0) != 0)
        return FALSE;
    if (Context->Bar0 == NULL) {
        AppleBcmBtRecordRefusedAccess(Context, "BAR0", AppleBcmBtBar0,
                                      AppleBcmBtBarRefusalNotMapped, 0, Offset,
                                      Length);
        return FALSE;
    }
    if (!AppleBcmBtPlanBarAccess(Context->Bar0Length, Offset, Length)) {
        AppleBcmBtRecordRefusedAccess(Context, "BAR0", AppleBcmBtBar0,
                                      AppleBcmBtBarRefusalOutOfAperture,
                                      Context->Bar0Length, Offset, Length);
        return FALSE;
    }
    /*
     * THE CHECK THE APERTURE LENGTH CANNOT MAKE.
     *
     * BAR0 is a WINDOW. Configuration dwords 0x70/0x74/0x78/0x80/0x84 choose
     * which backplane addresses it decodes, and until they are programmed the
     * aperture is inside the granted length and still dead -- BAR0+0x415c, the
     * OTP this driver reads first, is measured to abort in exactly that state.
     * "Inside the aperture" was therefore never the same claim as "the device
     * will answer", and on this platform the difference is a boot: a read of a
     * dead window takes a synchronous external abort the guest never returns
     * from, and a posted WRITE into one does not even abort -- it wedges the
     * machine until a power cycle.
     *
     * So the ordering is now enforced rather than merely observed. Nothing
     * touches BAR0 before AppleBcmBtProgramConfigWindows has succeeded. That
     * ordering is already correct in the current start path; this makes it a
     * property of the code instead of a property of the sequence somebody
     * happened to write, and any future caller that gets it wrong is refused
     * with a named reason instead of taking the machine down.
     */
    if (!Context->VendorWindowsProgrammed) {
        AppleBcmBtRecordRefusedAccess(
            Context, "BAR0", AppleBcmBtBar0,
            AppleBcmBtBarRefusalWindowNotProgrammed, Context->Bar0Length,
            Offset, Length);
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN
AppleBcmBtBar0Write32(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Offset,
                      ULONG Value)
{
    if (!AppleBcmBtBar0Plan(Context, Offset, sizeof(ULONG)))
        return FALSE;
    WRITE_REGISTER_ULONG((PULONG)(Context->Bar0 + Offset), Value);
    return TRUE;
}

/*
 * A whole byte range of BAR0, planned ONCE for the whole range before the
 * first byte is touched. The OTP read is the only user and is the FIRST BAR
 * access the driver ever makes; planning per-byte inside the loop would still
 * be correct but would say nothing useful in the log, and planning nothing at
 * all is what this whole change exists to stop.
 */
static BOOLEAN
AppleBcmBtBar0ReadBytes(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Offset,
                        PUCHAR Buffer, ULONG Length)
{
    ULONG index;

    if (!AppleBcmBtBar0Plan(Context, Offset, Length))
        return FALSE;
    for (index = 0; index < Length; index++)
        Buffer[index] = READ_REGISTER_UCHAR(Context->Bar0 + Offset + index);
    return TRUE;
}

/*
 * BAR2. Register is the hci_bcm4377.c BCM4377_BAR2_* constant ONLY; the
 * per-variant Bar2Offset is added inside AppleBcmBtPlanBar2Access, in 64-bit,
 * and nowhere else. Every call site used to spell the sum itself
 * (`offset + APPLE_BCM_BT_BAR2_...`), twelve times over.
 */
static BOOLEAN
AppleBcmBtBar2Plan(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Register,
                   ULONG Length, PULONG Effective)
{
    uint32_t effective = 0;

    if (InterlockedCompareExchange(&Context->BarGateClosed, 0, 0) != 0)
        return FALSE;
    if (Context->Bar2 == NULL) {
        AppleBcmBtRecordRefusedAccess(Context, "BAR2", AppleBcmBtBar2,
                                      AppleBcmBtBarRefusalNotMapped, 0,
                                      Register, Length);
        return FALSE;
    }
    if (!AppleBcmBtPlanBar2Access(Context->Bar2Length, Context->Bar2Offset,
                                  Register, Length, &effective)) {
        AppleBcmBtRecordRefusedAccess(Context, "BAR2", AppleBcmBtBar2,
                                      AppleBcmBtBarRefusalOutOfAperture,
                                      Context->Bar2Length,
                                      Context->Bar2Offset + Register, Length);
        return FALSE;
    }
    /* BAR2's decode is chosen by configuration dword 0x84, so it carries the
     * same precondition BAR0 does and for the same measured reason. */
    if (!Context->VendorWindowsProgrammed) {
        AppleBcmBtRecordRefusedAccess(
            Context, "BAR2", AppleBcmBtBar2,
            AppleBcmBtBarRefusalWindowNotProgrammed, Context->Bar2Length,
            Context->Bar2Offset + Register, Length);
        return FALSE;
    }
    *Effective = (ULONG)effective;
    return TRUE;
}

static BOOLEAN
AppleBcmBtBar2Read32(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Register,
                     PULONG Value)
{
    ULONG effective = 0;

    if (!AppleBcmBtBar2Plan(Context, Register, sizeof(ULONG), &effective))
        return FALSE;
    *Value = READ_REGISTER_ULONG((PULONG)(Context->Bar2 + effective));
    return TRUE;
}

static BOOLEAN
AppleBcmBtBar2Write32(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Register,
                      ULONG Value)
{
    ULONG effective = 0;

    if (!AppleBcmBtBar2Plan(Context, Register, sizeof(ULONG), &effective))
        return FALSE;
    WRITE_REGISTER_ULONG((PULONG)(Context->Bar2 + effective), Value);
    return TRUE;
}

static NTSTATUS
AppleBcmBtWaitRegister(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Register,
                       ULONG Expected, ULONG TimeoutMilliseconds)
{
    LARGE_INTEGER interval;
    ULONG elapsed;

    interval.QuadPart = -10 * 1000;
    for (elapsed = 0; elapsed < TimeoutMilliseconds; elapsed++) {
        ULONG observed = 0;

        if (!AppleBcmBtBar2Read32(Context, Register, &observed))
            return AppleBcmBtBarRefusalStatus();
        if (observed == Expected)
            return STATUS_SUCCESS;
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS
AppleBcmBtCreateCommonBuffers(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    WDF_DMA_ENABLER_CONFIG dmaConfig;
    NTSTATUS status;

    WDF_DMA_ENABLER_CONFIG_INIT(&dmaConfig, WdfDmaProfilePacket, 1024 * 1024);
    dmaConfig.WdmDmaVersionOverride = 3;
    status = WdfDmaEnablerCreate(Context->Device, &dmaConfig,
                                 WDF_NO_OBJECT_ATTRIBUTES,
                                 &Context->DmaEnabler);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfCommonBufferCreate(Context->DmaEnabler, PAGE_SIZE,
                                   WDF_NO_OBJECT_ATTRIBUTES,
                                   &Context->FirmwareBuffer);
    if (!NT_SUCCESS(status))
        return status;
    status = WdfCommonBufferCreate(Context->DmaEnabler, APPLE_BCM_BT_DMA_SIZE,
                                   WDF_NO_OBJECT_ATTRIBUTES,
                                   &Context->ContextBuffer);
    if (!NT_SUCCESS(status))
        return status;
    status = WdfCommonBufferCreate(Context->DmaEnabler,
                                   APPLE_BCM_BT_ACL_PAYLOAD_POOL_SIZE,
                                   WDF_NO_OBJECT_ATTRIBUTES,
                                   &Context->AclH2dPayloadBuffer);
    if (!NT_SUCCESS(status))
        return status;
    return WdfCommonBufferCreate(Context->DmaEnabler,
                                 APPLE_BCM_BT_ACL_PAYLOAD_POOL_SIZE,
                                 WDF_NO_OBJECT_ATTRIBUTES,
                                 &Context->AclD2hPayloadBuffer);
}

/*
 * The two transports differ ONLY in where the shared converged-IPC region
 * lives and what device-visible address names it:
 *
 *   synthetic (QEMU): a WDFCOMMONBUFFER; the "logical address" the HAL hands
 *                     back is the address the model consumes directly.
 *   physical:         a slice of the single DART-mapped arena; the
 *                     device-visible address is the IOVA the provider
 *                     returned, and a WDF logical address would be a raw
 *                     physical address that faults in the deny-all SID-1
 *                     domain.
 *
 * Routing both through these two accessors means every ring, context and
 * doorbell routine below is written once and is identical on both paths --
 * which is what lets the synthetic path keep serving as the regression net for
 * the physical one.
 */
static PUCHAR
AppleBcmBtDmaVirtual(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Offset)
{
    if (Context->PhysicalDevice)
        return Context->ContextVirtual + Offset;
    return (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(
               Context->ContextBuffer) + Offset;
}

static ULONGLONG
AppleBcmBtDmaLogical(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Offset)
{
    PHYSICAL_ADDRESS address;

    if (Context->PhysicalDevice)
        return Context->ContextIova + Offset;
    address = WdfCommonBufferGetAlignedLogicalAddress(Context->ContextBuffer);
    return (ULONGLONG)address.QuadPart + Offset;
}

/* Same split for the two ACL mapped-payload pools. */
static PUCHAR
AppleBcmBtAclPoolVirtual(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, BOOLEAN H2d)
{
    if (Context->PhysicalDevice)
        return H2d ? Context->AclH2dVirtual : Context->AclD2hVirtual;
    return (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(
        H2d ? Context->AclH2dPayloadBuffer : Context->AclD2hPayloadBuffer);
}

static ULONGLONG
AppleBcmBtAclPoolDeviceAddress(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                              BOOLEAN H2d)
{
    PHYSICAL_ADDRESS address;

    if (Context->PhysicalDevice)
        return H2d ? Context->AclH2dIova : Context->AclD2hIova;
    address = WdfCommonBufferGetAlignedLogicalAddress(
        H2d ? Context->AclH2dPayloadBuffer : Context->AclD2hPayloadBuffer);
    return (ULONGLONG)address.QuadPart;
}

/* TRUE once the shared converged-IPC region exists on whichever transport is
 * in use; replaces the old direct ContextBuffer != NULL test, which is always
 * NULL on the physical path. */
static BOOLEAN
AppleBcmBtDmaRegionReady(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    if (Context->PhysicalDevice)
        return Context->ArenaReady && Context->ContextVirtual != NULL;
    return Context->ContextBuffer != NULL;
}

/* Forward declaration: the drain function is shared by the DPC and by every
 * synchronous sender's bounded poll loop. */
static VOID AppleBcmBtDrainCompletionRings(
    PAPPLE_BCM_BT_DEVICE_CONTEXT Context, UCHAR Source);

/* Microsecond delta against the counter frequency captured at DeviceAdd. */
static ULONGLONG
AppleBcmBtNowQpc(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    LARGE_INTEGER frequency;
    LARGE_INTEGER now = KeQueryPerformanceCounter(&frequency);

    if (Context->PerformanceFrequency == 0)
        Context->PerformanceFrequency = (ULONGLONG)frequency.QuadPart;
    return (ULONGLONG)now.QuadPart;
}

/* Raise an interlocked high-water mark to Value, if Value is higher. */
static VOID
AppleBcmBtRaiseHighWater(volatile LONG *Mark, ULONG Value)
{
    LONG want = Value > 0x7fffffffu ? 0x7fffffff : (LONG)Value;
    LONG seen;

    for (;;) {
        seen = InterlockedCompareExchange(Mark, 0, 0);
        if (seen >= want)
            return;
        if (InterlockedCompareExchange(Mark, want, seen) == seen)
            return;
    }
}

/*
 * Waits for a routed completion to satisfy *Pending, draining the completion
 * rings ourselves on a bounded schedule.
 *
 * This is the single wait primitive for both transports and both interrupt
 * situations:
 *   - synthetic: no interrupt exists at all, so the drain calls below are the
 *     only consumer and this is a pure (bounded) poll.
 *   - physical with MSI delivering: the DPC drains first and signals Event, so
 *     the very first KeWaitForSingleObject returns and no polling happens.
 *   - physical with MSI NOT delivering (the current J414s situation): the
 *     10 ms wait expires, we drain from this thread instead, and the caller
 *     records that a polled fallback was needed. Bring-up still completes and
 *     the log says plainly that it did so without interrupts.
 *
 * It is deliberately NOT an unbounded poll and never reports success without a
 * real routed completion.
 */
static NTSTATUS
AppleBcmBtWaitRouted(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, PKEVENT Event,
                     volatile BOOLEAN *Pending, ULONG TimeoutMilliseconds,
                     PCSTR Stage)
{
    const ULONG sliceMs = 10;
    LARGE_INTEGER timeout;
    ULONG elapsed;

    timeout.QuadPart = -((LONGLONG)sliceMs * 10 * 1000);
    for (elapsed = 0; elapsed < TimeoutMilliseconds; elapsed += sliceMs) {
        NTSTATUS waitStatus = KeWaitForSingleObject(Event, Executive,
                                                    KernelMode, FALSE,
                                                    &timeout);

        KeMemoryBarrier();
        if (!*Pending)
            return STATUS_SUCCESS;
        if (waitStatus == STATUS_TIMEOUT) {
            /* No interrupt arrived within this slice. Do the interrupt's work
             * from here so a non-delivering MSI cannot wedge bring-up. */
            if (Context->PhysicalDevice && Context->Interrupt != NULL &&
                !Context->PolledFallbackUsed) {
                Context->PolledFallbackUsed = TRUE;
                BT_LOG(DPFLTR_WARNING_LEVEL,
                      "stage=%hs no MSI delivery within %lu ms; falling back "
                      "to BOUNDED POLLED completion draining. This is a "
                      "fallback, NOT interrupt-driven operation -- the "
                      "platform MSI path is not working for this function\n",
                      Stage, sliceMs);
            }
            AppleBcmBtDrainCompletionRings(Context,
                                           AppleBcmBtDrainSourceCommandPoll);
            KeMemoryBarrier();
            if (!*Pending)
                return STATUS_SUCCESS;
        }
    }
    BT_LOG(DPFLTR_ERROR_LEVEL,
          "stage=%hs timed out after %lu ms waiting for a routed completion "
          "(interrupts seen so far: %ld, spurious: %ld). Nothing was "
          "fabricated; the transport is being failed closed\n",
          Stage, TimeoutMilliseconds, Context->InterruptCount,
          Context->SpuriousInterruptCount);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS
AppleBcmBtSendControl(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                      const VOID *Message)
{
    APPLE_BCM_BT_RING_STATE *state = (APPLE_BCM_BT_RING_STATE *)
        AppleBcmBtDmaVirtual(Context, APPLE_BCM_BT_RING_STATE_OFFSET);
    USHORT head = state->TransferHead[AppleBcmBtControlH2D];
    USHORT tail = state->TransferTail[AppleBcmBtControlH2D];
    USHORT next = (USHORT)((head + 1) % APPLE_BCM_BT_CONTROL_ENTRIES);
    ULONG stride = sizeof(APPLE_BCM_BT_TRANSFER_ENTRY) +
                   APPLE_BCM_BT_CONTROL_MESSAGE_SIZE;
    APPLE_BCM_BT_TRANSFER_ENTRY *entry;
    NTSTATUS status;

    if (next == tail)
        return STATUS_DEVICE_BUSY;
    entry = (APPLE_BCM_BT_TRANSFER_ENTRY *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_CONTROL_XFER_OFFSET + head * stride);
    AppleBcmBtBuildTransfer(entry,
        AppleBcmBtEncodeMessageId(Context->ControlGeneration, (UCHAR)head),
        0, APPLE_BCM_BT_CONTROL_MESSAGE_SIZE, FALSE);
    RtlCopyMemory((PUCHAR)entry + sizeof(*entry), Message,
                  APPLE_BCM_BT_CONTROL_MESSAGE_SIZE);

    /* Arm the routed-completion slot before the doorbell, so a completion that
     * lands immediately cannot be dropped for want of a waiter. */
    WdfSpinLockAcquire(Context->InterruptLock);
    KeClearEvent(&Context->ControlAckEvent);
    Context->ControlAckPending = TRUE;
    Context->ControlAckFailed = FALSE;
    WdfSpinLockRelease(Context->InterruptLock);

    AppleBcmDartArenaWriteBarrier();
    state->TransferHead[AppleBcmBtControlH2D] = next;
    AppleBcmDartArenaWriteBarrier();
    /* bcm4377_enqueue pokes sleep control before EVERY doorbell, control ring
     * included (hci_bcm4377.c:944-949 -- the function serves all rings). This
     * ring runs immediately after firmware boot, when the part is most likely
     * to have idled out. */
    if (!AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_SLEEP_CONTROL,
                               APPLE_BCM_BT_BAR0_SLEEP_CONTROL_AWAKE) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_DOORBELL,
                               AppleBcmBtEncodeDoorbell(0, next))) {
        WdfSpinLockAcquire(Context->InterruptLock);
        Context->ControlAckPending = FALSE;
        WdfSpinLockRelease(Context->InterruptLock);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    status = AppleBcmBtWaitRouted(Context, &Context->ControlAckEvent,
                                  &Context->ControlAckPending,
                                  APPLE_BCM_BT_TIMEOUT_MS, "control-ack");
    if (!NT_SUCCESS(status)) {
        WdfSpinLockAcquire(Context->InterruptLock);
        Context->ControlAckPending = FALSE;
        WdfSpinLockRelease(Context->InterruptLock);
        return status;
    }
    if (Context->ControlAckFailed) {
        BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
              "control ring completion failed validation (ring id / message "
              "generation mismatch)\n");
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    return STATUS_SUCCESS;
}

/*
 * Creates one completion or transfer ring from the shared topology table
 * (AppleBcmBtGetCompletionRingConfig/AppleBcmBtGetTransferRingConfig).
 * Doorbells/ring ids/completion-ring assignments are firmware-hardcoded
 * (see the table's comment in AppleBcmBluetoothCore.h); this only removes
 * the need to hand-transcribe them at each call site.
 */
static NTSTATUS
AppleBcmBtCreateCompletionRingById(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                                   uint8_t RingId)
{
    const APPLE_BCM_BT_COMPLETION_RING_CONFIG *config =
        AppleBcmBtGetCompletionRingConfig(RingId);
    APPLE_BCM_BT_CREATE_COMPLETION message;

    if (config == NULL)
        return STATUS_INVALID_PARAMETER;
    AppleBcmBtBuildCreateCompletion(
        &message, config->RingId,
        AppleBcmBtDmaLogical(Context, config->RingOffset), config->EntryCount,
        config->FooterSize);
    return AppleBcmBtSendControl(Context, &message);
}

static NTSTATUS
AppleBcmBtCreateTransferRingById(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                                 uint8_t RingId, UCHAR Generation)
{
    const APPLE_BCM_BT_TRANSFER_RING_CONFIG *config =
        AppleBcmBtGetTransferRingConfig(RingId);
    APPLE_BCM_BT_CREATE_TRANSFER message;
    APPLE_BCM_BT_RING_STATE *state;
    NTSTATUS status;

    if (config == NULL)
        return STATUS_INVALID_PARAMETER;

    AppleBcmBtBuildCreateTransfer(
        &message, config->RingId,
        config->Virtual ? 0 : AppleBcmBtDmaLogical(Context, config->RingOffset),
        config->EntryCount, config->CompletionRingId, config->Doorbell,
        config->FooterSize, config->Virtual, config->Sync);

    state = (APPLE_BCM_BT_RING_STATE *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET);
    state->TransferHead[config->RingId] = 0;
    state->TransferTail[config->RingId] = 0;

    status = AppleBcmBtSendControl(Context, &message);
    if (!NT_SUCCESS(status))
        return status;

    if (config->Virtual || config->D2hBuffersOnly) {
        if (config->D2hBuffersOnly) {
            PUCHAR payloadVirtual = config->RingId == AppleBcmBtAclD2H
                ? AppleBcmBtAclPoolVirtual(Context, FALSE)
                : NULL;
            ULONGLONG payloadDevice = config->RingId == AppleBcmBtAclD2H
                ? AppleBcmBtAclPoolDeviceAddress(Context, FALSE)
                : 0;
            ULONG entryIndex;

            if (payloadVirtual != NULL) {
                for (entryIndex = 0; entryIndex < config->EntryCount;
                     entryIndex++) {
                    APPLE_BCM_BT_TRANSFER_ENTRY *entry =
                        (APPLE_BCM_BT_TRANSFER_ENTRY *)AppleBcmBtDmaVirtual(
                            Context, config->RingOffset +
                                         entryIndex *
                                             sizeof(APPLE_BCM_BT_TRANSFER_ENTRY));

                    AppleBcmBtBuildTransfer(
                        entry,
                        AppleBcmBtEncodeMessageId(Generation,
                                                  (UCHAR)entryIndex),
                        payloadDevice +
                            entryIndex * config->MappedPayloadSize,
                        config->MappedPayloadSize, TRUE);
                }
            }
        }
        state->TransferHead[config->RingId] = 0xf;
        if (!AppleBcmBtBar0Write32(
                Context, APPLE_BCM_BT_BAR0_DOORBELL,
                AppleBcmBtEncodeDoorbell(config->Doorbell, 0xf)))
            return AppleBcmBtBarRefusalStatus();
    }

    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmBtSetupHciRings(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    NTSTATUS status;

    status = AppleBcmBtCreateCompletionRingById(Context, 1 /* hci/acl ack */);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmBtCreateCompletionRingById(Context, 2 /* hci/acl event */);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmBtCreateTransferRingById(Context, AppleBcmBtHciH2D,
                                              Context->HciGeneration);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmBtCreateTransferRingById(Context, AppleBcmBtHciD2H,
                                              Context->HciGeneration);
    if (NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_INFO_LEVEL, "%s",
               "HCI transfer and completion rings are ready\n");
    }
    return status;
}

/*
 * Best-effort SCO + ACL ring creation, additive to the core HCI rings
 * above. hci_bcm4377.c's bcm4377_hci_open() creates all seven transfer
 * rings and five completion rings unconditionally because their ids and
 * doorbells are hardcoded in firmware, so a fully compliant implementation
 * must attempt them too. This function never fails the caller: if any ring
 * create message times out (e.g. because the synthetic device model this
 * driver is validated against today only understands the core HCI rings),
 * it logs which stage failed and leaves ExtendedRingsReady FALSE rather
 * than aborting bring-up that already reached a working HCI milestone.
 */
static VOID
AppleBcmBtSetupExtendedRings(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    static const uint8_t completionRings[] = { 3, 4 };
    static const uint8_t transferRings[] = {
        AppleBcmBtScoH2D, AppleBcmBtScoD2H, AppleBcmBtAclH2D, AppleBcmBtAclD2H,
    };
    size_t index;
    NTSTATUS status;

    for (index = 0; index < sizeof(completionRings) / sizeof(completionRings[0]);
         index++) {
        status = AppleBcmBtCreateCompletionRingById(Context,
                                                    completionRings[index]);
        if (!NT_SUCCESS(status)) {
            BT_LOG(DPFLTR_WARNING_LEVEL,
                  "extended completion ring %u creation failed: 0x%x -- "
                  "leaving SCO/ACL rings disabled\n",
                  completionRings[index], status);
            return;
        }
    }

    Context->AclGeneration = Context->HciGeneration;
    Context->ScoGeneration = Context->HciGeneration;

    for (index = 0; index < sizeof(transferRings) / sizeof(transferRings[0]);
         index++) {
        UCHAR generation = transferRings[index] == AppleBcmBtAclH2D ||
                                   transferRings[index] == AppleBcmBtAclD2H
                               ? Context->AclGeneration
                               : Context->ScoGeneration;

        status = AppleBcmBtCreateTransferRingById(Context, transferRings[index],
                                                  generation);
        if (!NT_SUCCESS(status)) {
            BT_LOG(DPFLTR_WARNING_LEVEL,
                  "extended transfer ring %u creation failed: 0x%x -- "
                  "leaving SCO/ACL rings disabled\n",
                  transferRings[index], status);
            return;
        }
    }

    Context->ExtendedRingsReady = TRUE;
    AppleBcmBtTelemetrySetExtendedRings(&Context->Telemetry, TRUE);
    BT_LOG(DPFLTR_INFO_LEVEL, "%s",
          "SCO and ACL rings created; ACL data path is available\n");
}

static NTSTATUS
AppleBcmBtDestroyOneRing(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, uint16_t RingId,
                         BOOLEAN TransferRing)
{
    APPLE_BCM_BT_DESTROY_RING message;

    if (TransferRing)
        AppleBcmBtBuildDestroyTransfer(&message, RingId);
    else
        AppleBcmBtBuildDestroyCompletion(&message, RingId);
    return AppleBcmBtSendControl(Context, &message);
}

/*
 * hci_bcm4377.c:1377-1396 destroys every negotiated ring on close but keeps
 * the two control rings that belong to the RTI context. Use the same order.
 * A same-device restart retains that context and its DART arena, then creates
 * fresh HCI, SCO, and ACL rings through the retained control ring.
 *
 * Continue after a refused destroy, as upstream does, but stop after a timeout
 * because the remaining requests use the same unresponsive control ring.
 */
static BOOLEAN
AppleBcmBtDestroyRingsOrderly(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    /* hci_bcm4377.c:1383-1388 -- acl_d2h, acl_h2d, sco_d2h, sco_h2d,
     * hci_d2h, hci_h2d. */
    static const uint8_t extendedTransfers[] = {
        AppleBcmBtAclD2H, AppleBcmBtAclH2D, AppleBcmBtScoD2H, AppleBcmBtScoH2D,
    };
    static const uint8_t hciTransfers[] = {
        AppleBcmBtHciD2H, AppleBcmBtHciH2D,
    };
    /* hci_bcm4377.c:1390-1393 -- sco_event, sco_ack, hci_acl_event,
     * hci_acl_ack: completion ids 4, 3, 2, 1. */
    static const uint8_t extendedCompletions[] = { 4, 3 };
    static const uint8_t hciCompletions[] = { 2, 1 };
    UCHAR attempted = 0;
    UCHAR destroyed = 0;
    NTSTATUS firstFailure = STATUS_SUCCESS;
    BOOLEAN timedOut = FALSE;
    size_t index;
    NTSTATUS status;

    for (index = 0;
         !timedOut && Context->ExtendedRingsReady &&
         index < sizeof(extendedTransfers) / sizeof(extendedTransfers[0]);
         index++) {
        attempted++;
        status = AppleBcmBtDestroyOneRing(Context, extendedTransfers[index],
                                          TRUE);
        if (NT_SUCCESS(status))
            destroyed++;
        else if (NT_SUCCESS(firstFailure))
            firstFailure = status;
        if (status == STATUS_IO_TIMEOUT)
            timedOut = TRUE;
    }
    for (index = 0;
         !timedOut && index < sizeof(hciTransfers) / sizeof(hciTransfers[0]);
         index++) {
        attempted++;
        status = AppleBcmBtDestroyOneRing(Context, hciTransfers[index], TRUE);
        if (NT_SUCCESS(status))
            destroyed++;
        else if (NT_SUCCESS(firstFailure))
            firstFailure = status;
        if (status == STATUS_IO_TIMEOUT)
            timedOut = TRUE;
    }
    for (index = 0;
         !timedOut && Context->ExtendedRingsReady &&
         index < sizeof(extendedCompletions) / sizeof(extendedCompletions[0]);
         index++) {
        attempted++;
        status = AppleBcmBtDestroyOneRing(Context, extendedCompletions[index],
                                          FALSE);
        if (NT_SUCCESS(status))
            destroyed++;
        else if (NT_SUCCESS(firstFailure))
            firstFailure = status;
        if (status == STATUS_IO_TIMEOUT)
            timedOut = TRUE;
    }
    for (index = 0;
         !timedOut && index < sizeof(hciCompletions) / sizeof(hciCompletions[0]);
         index++) {
        attempted++;
        status = AppleBcmBtDestroyOneRing(Context, hciCompletions[index],
                                          FALSE);
        if (NT_SUCCESS(status))
            destroyed++;
        else if (NT_SUCCESS(firstFailure))
            firstFailure = status;
        if (status == STATUS_IO_TIMEOUT)
            timedOut = TRUE;
    }

    AppleBcmBtTelemetrySetTeardownRings(&Context->Telemetry, attempted,
                                        destroyed, (uint32_t)firstFailure);
    BT_LOG(NT_SUCCESS(firstFailure) ? DPFLTR_INFO_LEVEL : DPFLTR_WARNING_LEVEL,
          "stage=teardown ring destroys: %lu of %lu acknowledged "
          "(first-failure=0x%08lx timed-out=%lu). The hci_close-equivalent "
          "teardown %hs; the host-window revoke below covers whatever "
          "remains\n",
          (ULONG)destroyed, (ULONG)attempted, firstFailure, (ULONG)timedOut,
          destroyed == attempted ? "is complete" : "was cut short");
    return !timedOut && destroyed == attempted;
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kBcmBtGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

/* Screen off may stop the drain only where interrupts have proven to arrive;
 * without them (J416s: MSI never delivers) every HCI command times out. */
static BOOLEAN
AppleBcmBtPollPaused(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    return InterlockedCompareExchange(&Context->DisplayOff, 0, 0) != 0 &&
           InterlockedCompareExchange(&Context->InterruptCount, 0, 0) > 0;
}

static NTSTATUS
AppleBcmBtDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context = (PAPPLE_BCM_BT_DEVICE_CONTEXT)Context;
    LONG off;
    LONG prev;

    if (context == NULL || SettingGuid == NULL || Value == NULL ||
        ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kBcmBtGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    prev = InterlockedExchange(&context->DisplayOff, off);
    if (context->PollTimer == NULL)
        return STATUS_SUCCESS;

    if (off != 0) {
        if (AppleBcmBtPollPaused(context))
            (VOID)WdfTimerStop(context->PollTimer, FALSE);
    } else if (prev != 0 && context->TransportReady &&
               InterlockedCompareExchange(&context->PollStopping, 0, 0) == 0 &&
               context->PollIntervalMs != 0) {
        ULONG interval = (context->PollTimerBackedOff &&
                          context->PollIdleIntervalMs != 0)
                             ? context->PollIdleIntervalMs
                             : context->PollIntervalMs;
        (VOID)WdfTimerStart(context->PollTimer,
                            WDF_REL_TIMEOUT_IN_MS(interval));
    }
    return STATUS_SUCCESS;
}

/*
 * ARM THE ONE-SHOT SELF-REARMING DRAIN. Starts at PollIntervalMs (or
 * PollIdleIntervalMs if already backed off) unless DisplayOff is active.
 */
static VOID
AppleBcmBtStartPollTimer(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    ULONG interval;

    if (Context->PollTimer == NULL)
        return;
    InterlockedExchange(&Context->PollStopping, 0);
    if (AppleBcmBtPollPaused(Context))
        return;
    interval = (Context->PollTimerBackedOff && Context->PollIdleIntervalMs != 0)
                   ? Context->PollIdleIntervalMs
                   : Context->PollIntervalMs;
    (VOID)WdfTimerStart(Context->PollTimer,
                        WDF_REL_TIMEOUT_IN_MS(interval));
    BT_LOG(DPFLTR_INFO_LEVEL,
          "one-shot completion-ring drain armed at %lu ms; an unsolicited "
          "event no longer waits for the next host command\n",
          interval);
}

/* BTHX queues cannot be power managed: BthMini queries the transport before
 * the child reaches D0. Stop dispatch while BARs and rings are unavailable,
 * then cancel the old stack instance's reads from the two manual queues. */
static VOID
AppleBcmBtStopBthxIo(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    if (Context->BthxQueue != NULL && !Context->BthxQueueStopped) {
        WdfIoQueueStopSynchronously(Context->BthxQueue);
        Context->BthxQueueStopped = TRUE;
    }
    if (!Context->PendingReadsPurged) {
        WdfIoQueuePurgeSynchronously(Context->PendingEventReads);
        WdfIoQueuePurgeSynchronously(Context->PendingAclReads);
        Context->PendingReadsPurged = TRUE;
    }
}

static VOID
AppleBcmBtStartBthxIo(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    if (Context->PendingReadsPurged) {
        WdfIoQueueStart(Context->PendingEventReads);
        WdfIoQueueStart(Context->PendingAclReads);
        Context->PendingReadsPurged = FALSE;
    }
    if (Context->BthxQueue != NULL && Context->BthxQueueStopped) {
        WdfIoQueueStart(Context->BthxQueue);
        Context->BthxQueueStopped = FALSE;
    }
}

static NTSTATUS
AppleBcmBtSendHciCommand(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                         const UCHAR *Command, ULONG CommandLength,
                         UCHAR *Event, PULONG EventLength,
                         BOOLEAN SuppressPublish)
{
    APPLE_BCM_BT_RING_STATE *state;
    USHORT head, tail, next;
    ULONG transferStride = sizeof(APPLE_BCM_BT_TRANSFER_ENTRY) +
                           APPLE_BCM_BT_HCI_FOOTER_SIZE;
    APPLE_BCM_BT_TRANSFER_ENTRY *entry;
    USHORT opcode;
    BOOLEAN ringBusy = FALSE;
    BOOLEAN barOk = FALSE;
    NTSTATUS status;

    if (!Context->TransportReady || CommandLength < 3 ||
        CommandLength > APPLE_BCM_BT_HCI_FOOTER_SIZE)
        return STATUS_INVALID_PARAMETER;

    opcode = (USHORT)((USHORT)Command[0] | ((USHORT)Command[1] << 8));

    if (SuppressPublish) {
        WdfSpinLockAcquire(Context->InterruptLock);
        KeClearEvent(&Context->CommandEvent);
        Context->CommandPending = TRUE;
        Context->CommandResponseLength = 0;
        /* Only the driver's private bring-up commands own the synchronous
         * waiter. Host commands are asynchronous transport writes; claiming
         * their reply here would serialize WRITE_HCI with READ_HCI and violate
         * BTHX's split transmit/receive contract. */
        Context->CommandPendingOpcode = opcode;
        Context->CommandSuppressPublish = TRUE;
        Context->CommandSentQpc = AppleBcmBtNowQpc(Context);
        WdfSpinLockRelease(Context->InterruptLock);
    }

    WdfSpinLockAcquire(Context->RingLock);
    state = (APPLE_BCM_BT_RING_STATE *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET);
    head = state->TransferHead[AppleBcmBtHciH2D];
    tail = state->TransferTail[AppleBcmBtHciH2D];
    next = (USHORT)((head + 1) % APPLE_BCM_BT_HCI_ENTRIES);
    if (next == tail) {
        ringBusy = TRUE;
    } else {
        entry = (APPLE_BCM_BT_TRANSFER_ENTRY *)AppleBcmBtDmaVirtual(
            Context, APPLE_BCM_BT_HCI_XFER_OFFSET + head * transferStride);
        AppleBcmBtBuildTransfer(
            entry,
            AppleBcmBtEncodeMessageId(Context->HciGeneration, (UCHAR)head), 0,
            (USHORT)CommandLength, FALSE);
        RtlCopyMemory((PUCHAR)entry + sizeof(*entry), Command, CommandLength);

        (VOID)InterlockedIncrement(&Context->HciCommandsWritten);
        if (opcode != 0)
            (VOID)InterlockedExchange(&Context->HciLastCommandOpcode,
                                      (LONG)opcode + 1);

        AppleBcmDartArenaWriteBarrier();
        state->TransferHead[AppleBcmBtHciH2D] = next;
        AppleBcmDartArenaWriteBarrier();
        barOk = AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_SLEEP_CONTROL,
                                      APPLE_BCM_BT_BAR0_SLEEP_CONTROL_AWAKE) &&
                AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_DOORBELL,
                                      AppleBcmBtEncodeDoorbell(1, next));
    }
    WdfSpinLockRelease(Context->RingLock);

    if (ringBusy || !barOk) {
        if (SuppressPublish) {
            WdfSpinLockAcquire(Context->InterruptLock);
            Context->CommandPending = FALSE;
            Context->CommandPendingOpcode = 0;
            WdfSpinLockRelease(Context->InterruptLock);
        }
        return ringBusy ? STATUS_DEVICE_BUSY : STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* BTHX WRITE_HCI completes when the transport has accepted the bytes.
     * The controller reply is a separate READ_HCI event, exactly as in
     * Microsoft's serial HCI sample and Linux hci_bcm4377 enqueue(false). */
    if (!SuppressPublish)
        return STATUS_SUCCESS;

    status = AppleBcmBtWaitRouted(Context, &Context->CommandEvent,
                                  &Context->CommandPending,
                                  APPLE_BCM_BT_TIMEOUT_MS, "hci-command");
    if (!NT_SUCCESS(status)) {
        WdfSpinLockAcquire(Context->InterruptLock);
        Context->CommandPending = FALSE;
        Context->CommandPendingOpcode = 0;
        WdfSpinLockRelease(Context->InterruptLock);
        return status;
    }

    WdfSpinLockAcquire(Context->InterruptLock);
    if (Context->CommandResponseLength == 0 ||
        Context->CommandResponseLength > APPLE_BCM_BT_MAX_EVENT_SIZE) {
        WdfSpinLockRelease(Context->InterruptLock);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    *EventLength = Context->CommandResponseLength;
    RtlCopyMemory(Event, Context->CommandResponse,
                  Context->CommandResponseLength);
    WdfSpinLockRelease(Context->InterruptLock);
    return STATUS_SUCCESS;
}

/*
 * Fire-and-forget ACL H2D enqueue, matching hci_bcm4377.c
 * bcm4377_hci_send_frame()'s non-blocking ACL path: the transport does not
 * wait for a response here, only for ring space. Response/ack bookkeeping
 * happens asynchronously through the completion ring (physical: the
 * interrupt DPC; synthetic: not yet wired to an async source -- see
 * AppleBcmBtEvtInterruptDpc's comment).
 */
static NTSTATUS
AppleBcmBtEnqueueAclFrame(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                          const UCHAR *Data, ULONG Length)
{
    APPLE_BCM_BT_RING_STATE *state;
    USHORT head, tail, next;
    APPLE_BCM_BT_TRANSFER_ENTRY *entry;
    PUCHAR payloadVirtual;
    ULONGLONG payloadDevice;
    BOOLEAN barOk;

    if (!Context->ExtendedRingsReady)
        return STATUS_NOT_SUPPORTED;
    if (Length == 0 || Length > APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE)
        return STATUS_INVALID_PARAMETER;

    WdfSpinLockAcquire(Context->RingLock);
    state = (APPLE_BCM_BT_RING_STATE *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET);
    head = state->TransferHead[AppleBcmBtAclH2D];
    tail = state->TransferTail[AppleBcmBtAclH2D];
    next = (USHORT)((head + 1) % APPLE_BCM_BT_ACL_ENTRIES);
    if (next == tail) {
        WdfSpinLockRelease(Context->RingLock);
        return STATUS_DEVICE_BUSY;
    }

    payloadVirtual = AppleBcmBtAclPoolVirtual(Context, TRUE) +
                     head * APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE;
    payloadDevice = AppleBcmBtAclPoolDeviceAddress(Context, TRUE);
    RtlCopyMemory(payloadVirtual, Data, Length);

    entry = (APPLE_BCM_BT_TRANSFER_ENTRY *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_ACL_H2D_OFFSET +
                     head * sizeof(APPLE_BCM_BT_TRANSFER_ENTRY));
    AppleBcmBtBuildTransfer(
        entry, AppleBcmBtEncodeMessageId(Context->AclGeneration, (UCHAR)head),
        payloadDevice + head * APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE,
        (UINT16)Length, TRUE);
    AppleBcmDartArenaWriteBarrier();
    state->TransferHead[AppleBcmBtAclH2D] = next;
    AppleBcmDartArenaWriteBarrier();
    barOk = AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_SLEEP_CONTROL,
                                  APPLE_BCM_BT_BAR0_SLEEP_CONTROL_AWAKE) &&
            AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_DOORBELL,
                                  AppleBcmBtEncodeDoorbell(3, next));
    WdfSpinLockRelease(Context->RingLock);
    if (!barOk)
        return AppleBcmBtBarRefusalStatus();
    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmBtEnqueueScoFrame(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                          const UCHAR *Data, ULONG Length)
{
    APPLE_BCM_BT_RING_STATE *state;
    USHORT head, tail, next;
    ULONG stride;
    APPLE_BCM_BT_TRANSFER_ENTRY *entry;
    BOOLEAN barOk;

    if (Context == NULL || Data == NULL ||
        Length < APPLE_BCM_BT_SCO_HDR_SIZE ||
        Length > APPLE_BCM_BT_SCO_FOOTER_SIZE)
        return STATUS_INVALID_PARAMETER;
    if (!Context->TransportReady || !Context->ExtendedRingsReady ||
        InterlockedCompareExchange(&Context->BarGateClosed, 0, 0) != 0)
        return STATUS_DEVICE_NOT_READY;

    WdfSpinLockAcquire(Context->RingLock);
    state = (APPLE_BCM_BT_RING_STATE *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET);
    head = state->TransferHead[AppleBcmBtScoH2D];
    tail = state->TransferTail[AppleBcmBtScoH2D];
    next = (USHORT)((head + 1u) % APPLE_BCM_BT_SCO_ENTRIES);
    if (next == tail) {
        WdfSpinLockRelease(Context->RingLock);
        (VOID)InterlockedIncrement(&Context->ScoOutboundErrors);
        return STATUS_DEVICE_BUSY;
    }

    stride = sizeof(APPLE_BCM_BT_TRANSFER_ENTRY) + APPLE_BCM_BT_SCO_FOOTER_SIZE;
    entry = (APPLE_BCM_BT_TRANSFER_ENTRY *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_SCO_XFER_OFFSET + head * stride);
    AppleBcmBtBuildTransfer(
        entry, AppleBcmBtEncodeMessageId(Context->ScoGeneration, (UCHAR)head),
        0, (UINT16)Length, FALSE);
    RtlCopyMemory((PUCHAR)entry + sizeof(*entry), Data, Length);

    AppleBcmDartArenaWriteBarrier();
    barOk = AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_SLEEP_CONTROL,
                                  APPLE_BCM_BT_BAR0_SLEEP_CONTROL_AWAKE);
    if (barOk) {
        state->TransferHead[AppleBcmBtScoH2D] = next;
        AppleBcmDartArenaWriteBarrier();
    }
    /*
     * Do NOT ring Doorbell 6 on SCO_H2D. Upstream Linux hci_bcm4377.c:957
     * skips doorbells for sync rings (`if (!ring->sync)`). Doorbell 6 is
     * shared with SCO_D2H credit returns (`AppleBcmBtCreditD2hRing`), so
     * writing SCO_H2D's head to Doorbell 6 corrupts firmware's SCO_D2H
     * doorbell state and wedges the BCM4388 controller.
     */
    WdfSpinLockRelease(Context->RingLock);

    if (!barOk) {
        (VOID)InterlockedIncrement(&Context->ScoOutboundErrors);
        return AppleBcmBtBarRefusalStatus();
    }
    (VOID)InterlockedIncrement(&Context->ScoOutboundFrames);
    return STATUS_SUCCESS;
}

VOID
AppleBcmBtClearScoLink(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    if (Context == NULL || Context->InterruptLock == NULL)
        return;

    WdfSpinLockAcquire(Context->InterruptLock);
    RtlZeroMemory(&Context->ScoLink, sizeof(Context->ScoLink));
    RtlZeroMemory(&Context->ScoHostConfig, sizeof(Context->ScoHostConfig));
    Context->ScoRxTail = Context->ScoRxHead;
    WdfSpinLockRelease(Context->InterruptLock);
}

ULONG
AppleBcmBtQueryScoTxRingState(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    APPLE_BCM_BT_RING_STATE *state;
    USHORT head = 0u;
    USHORT tail = 0u;

    if (Context == NULL || !Context->TransportReady ||
        !Context->ExtendedRingsReady || Context->RingLock == NULL)
        return 0u;

    WdfSpinLockAcquire(Context->RingLock);
    state = (APPLE_BCM_BT_RING_STATE *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET);
    if (state != NULL) {
        head = state->TransferHead[AppleBcmBtScoH2D];
        tail = state->TransferTail[AppleBcmBtScoH2D];
    }
    WdfSpinLockRelease(Context->RingLock);
    return (((ULONG)head << 16) | (ULONG)tail);
}

ULONG
AppleBcmBtQueryScoRxRingState(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    APPLE_BCM_BT_RING_STATE *state;
    USHORT head = 0u;
    USHORT tail = 0u;

    if (Context == NULL || !Context->TransportReady ||
        !Context->ExtendedRingsReady || Context->RingLock == NULL)
        return 0u;

    WdfSpinLockAcquire(Context->RingLock);
    state = (APPLE_BCM_BT_RING_STATE *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET);
    if (state != NULL) {
        head = state->TransferHead[AppleBcmBtScoD2H];
        tail = state->TransferTail[AppleBcmBtScoD2H];
    }
    WdfSpinLockRelease(Context->RingLock);
    return (((ULONG)head << 16) | (ULONG)tail);
}

VOID
AppleBcmBtDrainRingsForSco(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    if (Context == NULL || !Context->TransportReady ||
        InterlockedCompareExchange(&Context->BarGateClosed, 0, 0) != 0)
        return;
    AppleBcmBtDrainCompletionRings(Context, AppleBcmBtDrainSourceTimer);
}

NTSTATUS
AppleBcmBtEnsureScoRoutingHci(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    uint8_t cmd[8];
    size_t cmdLen;
    UCHAR event[APPLE_BCM_BT_MAX_EVENT_SIZE];
    ULONG eventLen = 0;
    NTSTATUS status;

    if (Context == NULL || !Context->PhysicalDevice ||
        !Context->TransportReady || !Context->ExtendedRingsReady)
        return STATUS_SUCCESS;

    if (InterlockedCompareExchange(&Context->ScoRoutingConfigured, 1, 0) != 0)
        return STATUS_SUCCESS;

    cmdLen = AppleBcmBtBuildWriteScoPcmIntParamCommand(
        cmd, sizeof(cmd), APPLE_BCM_BT_SCO_ROUTING_HCI);
    if (cmdLen == 0) {
        InterlockedExchange(&Context->ScoRoutingConfigured, 0);
        return STATUS_INVALID_PARAMETER;
    }

    status = AppleBcmBtSendHciCommand(Context, cmd, (ULONG)cmdLen, event,
                                      &eventLen, TRUE);
    if (NT_SUCCESS(status) && eventLen >= 6 && event[0] == 0x0e &&
        event[5] == 0x00) {
        BT_LOG(DPFLTR_INFO_LEVEL, "%s",
               "stage=sco-routing Broadcom 0xFC1C SCO_Routing=HCI accepted\n");
        return STATUS_SUCCESS;
    }

    BT_LOG(DPFLTR_WARNING_LEVEL,
           "stage=sco-routing Broadcom 0xFC1C returned status=0x%x "
           "(evLen=%lu ev0=0x%02x hciStatus=0x%02x); continuing\n",
           status, eventLen, eventLen >= 1 ? event[0] : 0xffu,
           eventLen >= 6 ? event[5] : 0xffu);
    return status;
}

static NTSTATUS
AppleBcmBtBootstrapSynthetic(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    PHYSICAL_ADDRESS firmwareAddress;
    PHYSICAL_ADDRESS contextAddress;
    APPLE_BCM_BT_CONTEXT_ADDRESSES addresses;
    APPLE_BCM_BT_CONTEXT *ipcContext;
    NTSTATUS status;

    status = AppleBcmBtCreateCommonBuffers(Context);
    if (!NT_SUCCESS(status))
        return status;

    RtlZeroMemory(WdfCommonBufferGetAlignedVirtualAddress(
                      Context->FirmwareBuffer), PAGE_SIZE);
    firmwareAddress = WdfCommonBufferGetAlignedLogicalAddress(
        Context->FirmwareBuffer);
    if (!AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_FW_LO,
                               firmwareAddress.LowPart) ||
        !AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_FW_HI,
                               (ULONG)firmwareAddress.HighPart) ||
        !AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_FW_SIZE, PAGE_SIZE) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_FW_DOORBELL, 0))
        return AppleBcmBtBarRefusalStatus();
    status = AppleBcmBtWaitRegister(Context, APPLE_BCM_BT_BAR2_BOOTSTAGE, 2,
                                    1000);
    if (!NT_SUCCESS(status))
        return status;

    if (!AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_RTI_CONTROL, 1))
        return AppleBcmBtBarRefusalStatus();
    status = AppleBcmBtWaitRegister(Context, APPLE_BCM_BT_BAR2_RTI_STATUS, 1,
                                    1000);
    if (!NT_SUCCESS(status))
        return status;

    RtlZeroMemory(WdfCommonBufferGetAlignedVirtualAddress(Context->ContextBuffer),
                  APPLE_BCM_BT_DMA_SIZE);
    addresses.PeripheralInfo = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_PERIPHERAL_OFFSET);
    addresses.CompletionHeads = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET +
                     FIELD_OFFSET(APPLE_BCM_BT_RING_STATE, CompletionHead));
    addresses.TransferTails = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET +
                     FIELD_OFFSET(APPLE_BCM_BT_RING_STATE, TransferTail));
    addresses.CompletionTails = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET +
                     FIELD_OFFSET(APPLE_BCM_BT_RING_STATE, CompletionTail));
    addresses.TransferHeads = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET +
                     FIELD_OFFSET(APPLE_BCM_BT_RING_STATE, TransferHead));
    addresses.ControlCompletionRing = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_CONTROL_ACK_OFFSET);
    addresses.ControlTransferRing = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_CONTROL_XFER_OFFSET);
    /* No scratch region is used (ScratchSize is passed as 0 below); this was
     * previously left uninitialized, so AppleBcmBtBuildContext copied a stack
     * value into a firmware-visible structure. */
    addresses.Scratch = 0;
    ipcContext = (APPLE_BCM_BT_CONTEXT *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_CONTEXT_OFFSET);
    AppleBcmBtBuildContext(ipcContext, &addresses,
                           APPLE_BCM_BT_CONTROL_ENTRIES,
                           APPLE_BCM_BT_CONTROL_ACK_ENTRIES, 0);
    contextAddress = WdfCommonBufferGetAlignedLogicalAddress(
        Context->ContextBuffer);
    if (!AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_CONTEXT_LO,
                               contextAddress.LowPart) ||
        !AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_CONTEXT_HI,
                               (ULONG)contextAddress.HighPart) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_RTI_CONTROL, 2))
        return AppleBcmBtBarRefusalStatus();
    status = AppleBcmBtWaitRegister(Context, APPLE_BCM_BT_BAR2_RTI_STATUS, 2,
                                    1000);
    if (NT_SUCCESS(status)) {
        Context->ControlGeneration = 1;
        Context->HciGeneration = 1;
        status = AppleBcmBtSetupHciRings(Context);
    }
    if (NT_SUCCESS(status)) {
        Context->TransportReady = TRUE;
        BT_LOG(DPFLTR_INFO_LEVEL, "%s",
               "synthetic firmware, RTI, and HCI ring bootstrap complete\n");
        AppleBcmBtSetupExtendedRings(Context);
        AppleBcmBtStartPollTimer(Context);
    }
    return status;
}

/* ------------------------------------------------------------------ *
 * Inbound (Event/ACL) delivery -- bounded queues + pended IOCTL service
 * ------------------------------------------------------------------ */

/*
 * Returns the status the request was completed with, so a caller that records
 * telemetry can record the truth. A short output buffer here is not a
 * theoretical failure: it is precisely what a BTHX_CAPABILITIES that
 * under-declares MaxAclTransferInSize produces, and it used to be invisible.
 */
static NTSTATUS
AppleBcmBtCompleteQueuedRequest(WDFREQUEST Request,
                                const APPLE_BCM_BT_INBOUND_FRAME *Frame,
                                BTHX_HCI_PACKET_TYPE Type)
{
    PBTHX_HCI_READ_WRITE_CONTEXT output;
    size_t outputSize;
    size_t required = AppleBcmBtBthxReadInformation(Frame->Length);
    NTSTATUS status;

    status = WdfRequestRetrieveOutputBuffer(Request, required, (PVOID *)&output,
                                            &outputSize);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return status;
    }
    output->DataLen = Frame->Length;
    output->Type = Type;
    RtlCopyMemory(output->Data, Frame->Data, Frame->Length);
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, required);
    return STATUS_SUCCESS;
}

/*
 * THE READER IS TAKEN FIRST, AND A FRAME IS NEVER CONSUMED WITHOUT ONE.
 *
 * THE BUG THIS REPLACES, AND WHY IT LOOKED LIKE A CONTROLLER FAULT.
 *
 * This loop used to peek the ring, CONSUME the frame, and only then ask for a
 * reader -- and when there was no reader it returned, having already destroyed
 * the frame. It was even labelled "frame is lost". On 2026-08-01, with the
 * radio finally live, that produced:
 *
 *     System log, provider BthMini, Event ID 3:
 *     "A command sent to the adapter has timed out. The adapter did not
 *      respond."
 *
 * ..and the pairing UI closing itself mid-scan, while inquiry results were
 * plainly arriving. The adapter had responded. This function threw the
 * response away.
 *
 * The original window was structural: the parent's sequential queue blocked
 * WRITE_HCI until a controller reply, preventing READ_HCI from dispatching.
 * WRITE_HCI is now enqueue-only, as BTHX requires, but retaining reader-first
 * ordering also covers startup, cancellation, and transient reader gaps.
 *
 * The fix is an ordering, not a heuristic: acquire a reader, then consume.
 * With no reader the frame simply stays in the ring, where the next
 * IOCTL_BTHX_READ_HCI finds it -- that handler already peeks the ring before
 * pending itself, so nothing else is needed to deliver it. A reader taken
 * speculatively when no frame turned up is handed straight back with
 * WdfRequestRequeue, so this can neither lose a frame nor swallow a request.
 */
static VOID
AppleBcmBtServicePendingQueue(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                              WDFQUEUE PendingQueue, APPLE_BCM_RING *Ring,
                              WDFSPINLOCK Lock, BTHX_HCI_PACKET_TYPE Type,
                              volatile LONG *NoReaderCount,
                              volatile LONG *DropCount)
{
    WDFREQUEST request;
    APPLE_BCM_BT_INBOUND_FRAME frame;
    BOOLEAN haveFrame;

    for (;;) {
        /*
         * Cheap pre-check so the common "nothing to deliver" case does not
         * churn a request in and out of the queue. It is only an optimisation:
         * the authoritative check is the one under the lock below, because the
         * ring can be emptied by a concurrent READ_HCI between the two.
         */
        WdfSpinLockAcquire(Lock);
        haveFrame = AppleBcmRingPeekRead(Ring) != NULL;
        WdfSpinLockRelease(Lock);
        if (!haveFrame)
            return;

        if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(PendingQueue, &request))) {
            /* No reader. The frame STAYS QUEUED for the next read. Counted
             * because it measures how hard the blocking write path is stalling
             * BthMini's read pump. */
            if (NoReaderCount != NULL)
                (VOID)InterlockedIncrement(NoReaderCount);
            return;
        }

        WdfSpinLockAcquire(Lock);
        haveFrame = FALSE;
        if (AppleBcmRingPeekRead(Ring) != NULL) {
            RtlCopyMemory(&frame, AppleBcmRingPeekRead(Ring), sizeof(frame));
            AppleBcmRingConsume(Ring);
            haveFrame = TRUE;
        }
        WdfSpinLockRelease(Lock);

        if (!haveFrame) {
            /* Raced with a concurrent reader. Give the request back rather
             * than completing it with nothing; it is still a perfectly good
             * pended read. */
            (VOID)WdfRequestRequeue(request);
            return;
        }
        /*
         * A delivery that FAILS still consumed the frame -- the request was
         * completed with an error and the bytes are gone. That is the last
         * remaining way an inbound frame can be lost, it happens when the
         * reader's buffer is shorter than the frame (i.e. when
         * MaxAclTransferInSize under-declares what this transport delivers),
         * and until now it was invisible. Counted with the queue-full drops,
         * because from the Bluetooth stack's point of view they are the same
         * event: a reply that never arrived.
         */
        if (!NT_SUCCESS(AppleBcmBtCompleteQueuedRequest(request, &frame,
                                                        Type))) {
            if (DropCount != NULL)
                (VOID)InterlockedIncrement(DropCount);
        } else if (Context != NULL) {
            (VOID)InterlockedIncrement(Type == HciPacketAclData
                                           ? &Context->InboundAclDelivered
                                           : &Context->InboundEventsDelivered);
            /*
             * ENQUEUE-TO-DELIVERY, which is the half of the latency this
             * driver owns. A large value here means the READ PUMP is the
             * bottleneck (cross-check HciNoReaderCount); a small value with a
             * slow session means the delay is upstream of the ring, i.e. in
             * how long the frame sat in the CONTROLLER's completion ring
             * before anything drained it -- which is what the Drain* source
             * counters answer.
             */
            if (frame.EnqueuedQpc != 0)
                AppleBcmBtRaiseHighWater(
                    &Context->MaxEventDeliveryLatencyUs,
                    AppleBcmBtQpcDeltaMicroseconds(
                        frame.EnqueuedQpc,
                        (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart,
                        Context->PerformanceFrequency));
            (VOID)InterlockedExchange(&Context->RuntimeDirty, 1);
        }
    }
}

/*
 * ENQUEUE ONLY. Safe to call with InterruptLock held.
 *
 * This half exists because completing an upper driver's request is the one
 * thing that must NOT happen under a driver spinlock, and the completion ring
 * drain does its whole walk under InterruptLock.
 */
static VOID
AppleBcmBtEnqueueInboundFrame(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                              APPLE_BCM_RING *Ring, const UCHAR *Data,
                              ULONG Length, BTHX_HCI_PACKET_TYPE Type)
{
    APPLE_BCM_BT_INBOUND_FRAME *slot;

    volatile LONG *drops = Type == HciPacketAclData ? &Context->HciAclDropCount
                                                    : &Context->HciEventDropCount;

    if (Length > sizeof(((APPLE_BCM_BT_INBOUND_FRAME *)0)->Data)) {
        (VOID)InterlockedIncrement(drops);
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "inbound %hs frame of %lu bytes exceeds the %lu-byte slot; "
              "DROPPED. If this is a Command Complete the Bluetooth stack will "
              "time the command out\n",
              Type == HciPacketAclData ? "ACL" : "event", Length,
              (ULONG)sizeof(((APPLE_BCM_BT_INBOUND_FRAME *)0)->Data));
        return;
    }

    WdfSpinLockAcquire(Context->EventLock);
    slot = (APPLE_BCM_BT_INBOUND_FRAME *)AppleBcmRingReserveWrite(Ring);
    if (slot == NULL && Type != HciPacketAclData) {
        /*
         * EVENT-QUEUE OVERFLOW EVICTS THE STALEST REFRESHABLE FRAME, NOT THE
         * ARRIVING ONE.
         *
         * The reference has no such queue to overflow -- bcm4377_handle_event
         * allocates an skb per frame and hands it straight to hci_recv_frame
         * (hci_bcm4377.c:686-692), unbounded. This driver's 32-slot queue used
         * to drop the ARRIVING frame when full, which under the Add-a-device
         * modal's scan flood has exactly the wrong bias: the frame most likely
         * to arrive at the END of a drained burst is the Command Complete /
         * Command Status for whatever the stack just wrote (scan enable,
         * inquiry cancel, remote name request) -- i.e. drop-newest
         * preferentially ate the one frame BthMini was timing, and a lost
         * reply is a BthMini Event-3 timeout and a torn-down radio.
         *
         * Policy: consume the OLDEST queued frame -- during a flood, an
         * advertising report the radio will re-produce within the scan window
         * -- and enqueue the arriving frame in its place, preserving order for
         * everything between. The head is never evicted when it is itself a
         * Command Complete/Status: a queued command reply is the one frame
         * that is NOT refreshable, so in that (delivery-stalled) corner the
         * arriving frame is dropped instead, exactly as before. Either way
         * exactly one frame is lost and HciEventDropCount still counts it;
         * EventOldestEvicted says which policy resolved it. Credits are
         * untouched: the completion-ring credit for every frame was already
         * returned unconditionally by the drain (AppleBcmBtCreditD2hRing),
         * exactly as hci_bcm4377.c:693-700 returns it on every path.
         */
        const APPLE_BCM_BT_INBOUND_FRAME *oldest =
            (const APPLE_BCM_BT_INBOUND_FRAME *)AppleBcmRingPeekRead(Ring);

        if (oldest != NULL && oldest->Length >= 1u &&
            oldest->Data[0] != APPLE_BCM_BT_HCI_EVT_COMMAND_COMPLETE &&
            oldest->Data[0] != APPLE_BCM_BT_HCI_EVT_COMMAND_STATUS) {
            (VOID)AppleBcmRingConsume(Ring);
            (VOID)InterlockedIncrement(&Context->EventOldestEvicted);
            (VOID)InterlockedIncrement(drops);
            slot = (APPLE_BCM_BT_INBOUND_FRAME *)AppleBcmRingReserveWrite(Ring);
        }
    }
    if (slot != NULL) {
        slot->Length = (uint16_t)Length;
        slot->EnqueuedQpc = (uint64_t)KeQueryPerformanceCounter(NULL).QuadPart;
        RtlCopyMemory(slot->Data, Data, Length);
        if (Type != HciPacketAclData) {
            /*
             * NORMALISE THE BCM4388'S RESERVED-PHY-BIT ERRATUM, ON OUR OWN
             * COPY, BEFORE THE WINDOWS STACK EVER SEES THE FRAME.
             *
             * This part sets reserved bits 5-7 of Primary_PHY and
             * Secondary_PHY in every LE Extended Advertising Report
             * (hci_bcm4377.c:502-505, :2521). Linux discards them in its HCI
             * core through a quirk (hci_event.c:6524-6528); Windows has no
             * quirk mechanism, so the transport is the only layer that can.
             *
             * Deliberately AFTER the copy: the source is the DART arena, which
             * is device-visible memory this driver must not write. Deliberately
             * gated off the ACL path, where these bytes are payload.
             */
            uint32_t reportsSeen = 0;
            uint32_t repliesSeen = 0;
            uint32_t fixed = AppleBcmBtFixupLeExtAdvReportPhy(
                slot->Data, Length, &reportsSeen);

            if (reportsSeen != 0) {
                (VOID)InterlockedExchangeAdd(&Context->LeExtAdvReports,
                                             (LONG)reportsSeen);
                if (fixed != 0)
                    (VOID)InterlockedExchangeAdd(&Context->LeExtAdvPhyFixups,
                                                 (LONG)fixed);
            }

            /*
             * THE SAME NORMALISATION FOR THE OTHER TWO QUIRKS IN THE
             * REFERENCE'S BCM4388 ENTRY (hci_bcm4377.c:2520-2522 declares
             * three; 0.21.0.0 ported only the PHY fixup above).
             *
             * broken_le_coded: the chip falsely claims LE Coded PHY in the
             * LE_Read_Local_Supported_Features (0x2003) reply. Linux's
             * HCI_QUIRK_BROKEN_LE_CODED (:2395-2396) makes le_coded_capable()
             * false (hci_core.h:1984-1986) so the host never scans or
             * connects on Coded PHY -- the configuration upstream commit
             * 41e9cdea9c4a measured as "fail to pair (reliably) ... pairing
             * appears to be completely broken" on this silicon family, and
             * the exact configuration the Add-a-device modal's LE EXTENDED
             * scan drives. Windows has no quirk mechanism, so the claim is
             * cleared here, in the reply itself, before BthPort reads it.
             *
             * broken_mws_transport_config: same shape, lower stakes -- the
             * Get_MWS_Transport_Layer_Configuration claim (octet 30 bit 3 of
             * the 0x1002 reply) is stripped so a host consulting it skips a
             * command whose implementation the vendor marks broken
             * (hci_core.h:2080, hci_sync.c:4810-4817).
             *
             * Both operate on our own copy, match their opcode on both bytes
             * (no other Command Complete is ever touched), and count
             * seen/stripped so the next capture PROVES whether the chip made
             * the claim and whether BthPort was ever shown it.
             */
            if (AppleBcmBtMaskLeCodedPhyClaim(slot->Data, Length,
                                              &repliesSeen))
                (VOID)InterlockedIncrement(&Context->LeCodedPhyStripped);
            if (repliesSeen != 0)
                (VOID)InterlockedIncrement(&Context->LeFeaturesReplies);
            if (AppleBcmBtMaskMwsTransportConfigClaim(slot->Data, Length,
                                                      &repliesSeen))
                (VOID)InterlockedIncrement(&Context->MwsSupportStripped);
            if (repliesSeen != 0)
                (VOID)InterlockedIncrement(&Context->LocalCommandsReplies);
        }
        /*
         * HOW CLOSE THE RING EVER CAME. A zero drop count only says the ring
         * never overflowed; without this it cannot say whether it came within
         * one slot of doing so, which is the difference between "the depth is
         * right" and "the depth is lucky".
         */
        AppleBcmBtRaiseHighWater(Type == HciPacketAclData
                                     ? &Context->AclQueueHighWater
                                     : &Context->EventQueueHighWater,
                                 (ULONG)AppleBcmRingReadable(Ring));
    }
    WdfSpinLockRelease(Context->EventLock);

    if (slot == NULL) {
        /*
         * THE ARRIVING FRAME IS LOST. For ACL this is the unchanged overflow
         * policy (ACL is ordered, flow-controlled payload; evicting queued
         * data would corrupt the stream just as surely). For events it is now
         * only the corner where the OLDEST queued frame is itself a Command
         * Complete/Status -- delivery fully stalled with a protected reply at
         * the head -- because the ordinary flood case above evicts the stalest
         * refreshable frame instead. The no-reader path drops nothing (it
         * leaves the frame queued), so a nonzero count here is unambiguous and
         * directly actionable: the queue was too shallow, or it was not
         * drained soon enough. Counted rather than only logged because the log
         * is not available on the machine this matters on.
         */
        (VOID)InterlockedIncrement(drops);
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "inbound %hs queue FULL (%u slots); dropping the arriving "
              "frame. A lost Command Complete is a BthMini command timeout\n",
              Type == HciPacketAclData ? "ACL" : "event",
              APPLE_BCM_BT_INBOUND_QUEUE_DEPTH - 1u);
    }
}

/*
 * COMPLETE PENDING READERS. MUST NOT be called with InterruptLock held.
 *
 * WHY THE SPLIT. AppleBcmBtDrainCompletionRings holds InterruptLock across its
 * entire ring walk, and it used to publish frames from inside that walk --
 * which ran BthMini's completion routine synchronously, at DISPATCH_LEVEL,
 * with one of this driver's spinlocks held. Every call involved is legal at
 * DISPATCH, so this was never an IRQL bug; it was an unbounded lock hold and a
 * deadlock against any lock BthMini takes in its own completion path. Until
 * the transport DDI started working, nothing was ever pended on these queues,
 * so it could not fire. It can now.
 */
static VOID
AppleBcmBtServiceInboundQueues(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    AppleBcmBtServicePendingQueue(Context, Context->PendingEventReads,
                                  &Context->EventQueue, Context->EventLock,
                                  HciPacketEvent, &Context->HciNoReaderCount,
                                  &Context->HciEventDropCount);
    AppleBcmBtServicePendingQueue(Context, Context->PendingAclReads,
                                  &Context->AclRxQueue, Context->EventLock,
                                  HciPacketAclData,
                                  &Context->HciNoReaderCount,
                                  &Context->HciAclDropCount);
}

/*
 * AppleBcmBtPublishFrame is GONE, deliberately.
 *
 * Its only caller was the synchronous write path re-injecting a Command
 * Complete the drain had already taken out of the stream -- which appended the
 * reply to the TAIL of a queue that had meanwhile filled with everything that
 * arrived after it. The drain now enqueues every inbound frame in controller
 * order and the waiter is signalled with a copy, so there is nothing left to
 * publish out of band. Removing the function rather than leaving it unused
 * makes re-introducing that ordering a compile error instead of a choice.
 */

/* ------------------------------------------------------------------ *
 * Physical-only: bus interface, config windows, reset, OTP, manifest
 * ------------------------------------------------------------------ */

static NTSTATUS
AppleBcmBtAcquireBusInterface(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    NTSTATUS status;

    status = WdfFdoQueryForInterface(
        Context->Device, &AppleBcmBtGuidBusInterfaceStandard,
        (PINTERFACE)&Context->BusInterface, sizeof(Context->BusInterface), 1,
        NULL);
    if (NT_SUCCESS(status))
        Context->BusInterfaceAcquired = TRUE;
    return status;
}

static VOID
AppleBcmBtReleaseBusInterface(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    if (Context->BusInterfaceAcquired &&
        Context->BusInterface.InterfaceDereference != NULL) {
        Context->BusInterface.InterfaceDereference(Context->BusInterface.Context);
    }
    Context->BusInterfaceAcquired = FALSE;
}

static NTSTATUS
AppleBcmBtConfigRead32(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Offset,
                       PULONG Value)
{
    ULONG got;

    got = Context->BusInterface.GetBusData(Context->BusInterface.Context,
                                           PCI_WHICHSPACE_CONFIG, Value,
                                           Offset, sizeof(*Value));
    if (got != sizeof(*Value)) {
        /* THE ONLY UNSTAMPED PRODUCER OF STATUS_DEVICE_NOT_READY, and it is
         * reachable from both callbacks. A record showing that status with no
         * precondition -- exactly what the 2026-08-02 warm restart produced --
         * used to be indistinguishable from every other refusal on the path. */
        AppleBcmBtTelemetrySetStartPathPrecondition(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtPreconditionConfigAccessShort);
        return STATUS_DEVICE_NOT_READY;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmBtConfigWrite32(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, ULONG Offset,
                        ULONG Value)
{
    ULONG set;

    set = Context->BusInterface.SetBusData(Context->BusInterface.Context,
                                           PCI_WHICHSPACE_CONFIG, &Value,
                                           Offset, sizeof(Value));
    if (set != sizeof(Value)) {
        AppleBcmBtTelemetrySetStartPathPrecondition(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtPreconditionConfigAccessShort);
        return STATUS_DEVICE_NOT_READY;
    }
    return STATUS_SUCCESS;
}

/*
 * Identify the part from configuration dword 0x00 and bind every per-variant
 * constant to it.
 *
 * This runs BEFORE the BARs are mapped and long before any of them is touched,
 * because everything the driver does to a BAR depends on the answer: which
 * BAR0 offset holds the OTP, and how far into BAR2 the register block sits.
 * The INF binds BCM4387 (DEV_5F71) to the same physical install section as
 * BCM4388 (DEV_5F72), and hci_bcm4377.c's variant table gives them DIFFERENT
 * values for both -- 4387 has otp_offset 0x413c and no bar2_offset at all, so
 * running BCM4388's numbers on one would have addressed BAR2 4 MiB high.
 *
 * Fails closed, with its own telemetry code, on any device id there is no
 * measured entry for. That is the whole point: a part this driver has never
 * seen must not be handed BCM4388's geometry on the assumption that they are
 * probably similar.
 */
static NTSTATUS
AppleBcmBtIdentifyVariant(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    ULONG identity = 0xffffffffu;
    uint16_t deviceId;
    NTSTATUS status;

    Context->Variant = NULL;
    status = AppleBcmBtConfigRead32(Context, APPLE_BCM_BT_CFG_VENDOR_DEVICE,
                                    &identity);
    if (!NT_SUCCESS(status) || AppleBcmBtConfigReadIsAllOnes(identity)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=variant status=0x%08lx configuration dword 0x00 reads "
              "0x%08lx; the function is absent or still in reset, so it cannot "
              "be identified and no BAR may be touched\n",
              status, identity);
        AppleBcmBtTelemetrySetTerminalGate(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtTerminalGateUnsupportedVariant);
        return NT_SUCCESS(status) ? STATUS_DEVICE_NOT_CONNECTED : status;
    }

    deviceId = AppleBcmBtDeviceIdFromConfigDword((uint32_t)identity);
    Context->Variant = AppleBcmBtGetVariant(deviceId);
    if (Context->Variant == NULL) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=variant PCI device id 0x%04x has no measured constant set "
              "in this driver. Its OTP window, its BAR2 register base and its "
              "chip id are ALL per-variant (hci_bcm4377.c bcm4377_hw_variants), "
              "and applying BCM4388's to another part is how an access lands "
              "outside an aperture and freezes the machine. Refusing to start\n",
              deviceId);
        AppleBcmBtTelemetrySetTerminalGate(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtTerminalGateUnsupportedVariant);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    BT_LOG(DPFLTR_INFO_LEVEL,
          "stage=variant identified device 0x%04x as chip 0x%04x: OTP window "
          "BAR0+0x%lx, BAR2 variant offset 0x%lx\n",
          deviceId, Context->Variant->ChipId,
          (ULONG)Context->Variant->OtpOffset,
          (ULONG)Context->Variant->Bar2Offset);
    return STATUS_SUCCESS;
}

/*
 * IS THIS DEVICE COLD, OR IS IT STILL RUNNING THE LAST INSTANCE'S FIRMWARE?
 *
 * Nothing in this driver had ever asked, and every warm restart on this
 * machine has failed while every cold boot has succeeded. See the long note in
 * AppleBcmBluetoothCore.h for the evidence and for why adoption is not an
 * option; this function is only the measurement.
 *
 * IT CANNOT FAULT. The five vendor window dwords are read from CONFIGURATION
 * space, which the host bridge answers whatever state the memory decodes are
 * in. BAR2 is touched ONLY after those five have established that a previous
 * instance of this driver programmed the windows -- i.e. only once the
 * aperture's decode is known, which is the precondition
 * AppleBcmBtBar2Plan enforces and the one an unprobed BAR read cannot satisfy.
 * On a cold part this function issues no MMIO at all.
 */
static ULONG
AppleBcmBtReadVendorWindowMask(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    APPLE_BCM_BT_CONFIG_WINDOWS expected;
    static const ULONG offsets[APPLE_BCM_BT_CONFIG_WINDOW_COUNT] = {
        0x80u, 0x70u, 0x74u, 0x78u, 0x84u
    };
    const uint32_t *values;
    ULONG mask = 0;
    ULONG index;

    AppleBcmBt4388GetConfigWindows(&expected);
    /* The struct's declaration order IS the offsets array's order; both are
     * stated once, next to each other, so they cannot drift apart silently. */
    values = &expected.Bar0Window1;

    for (index = 0; index < APPLE_BCM_BT_CONFIG_WINDOW_COUNT; index++) {
        ULONG observed = 0;

        if (!NT_SUCCESS(AppleBcmBtConfigRead32(Context, offsets[index],
                                                &observed)))
            break;
        if (observed == values[index])
            mask |= 1u << index;
    }

    return mask;
}

static VOID
AppleBcmBtProbeStartPath(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    ULONG mask;
    ULONG bootstage = 0xffffffffu;
    ULONG rtiStatus = 0xffffffffu;

    mask = AppleBcmBtReadVendorWindowMask(Context);

    if (mask == APPLE_BCM_BT_CONFIG_WINDOW_ALL) {
        /*
         * The windows are ours, so the apertures decode what this driver
         * chose and BAR2 is safe to read. Unblocking the gate here is not a
         * shortcut around it: the gate's whole claim is "the windows are
         * programmed", and that has just been verified against configuration
         * space rather than assumed. AppleBcmBtProgramConfigWindows clears it
         * again on entry, so this cannot leak into the cold path.
         */
        Context->VendorWindowsProgrammed = TRUE;
        if (!AppleBcmBtBar2Read32(Context, APPLE_BCM_BT_BAR2_BOOTSTAGE,
                                  &bootstage))
            bootstage = 0xffffffffu;
        if (!AppleBcmBtBar2Read32(Context, APPLE_BCM_BT_BAR2_RTI_STATUS,
                                  &rtiStatus))
            rtiStatus = 0xffffffffu;
    }

    Context->StartPath =
        AppleBcmBtClassifyStartPath(mask, bootstage, rtiStatus);
    /* Function-level reset is permanently retired on this combo die. */
    Context->StartPathWindowMask = mask;
    Context->StartPathBootstage = bootstage;
    Context->StartPathRtiStatus = rtiStatus;
    AppleBcmBtTelemetrySetStartPath(&Context->Telemetry, Context->StartPath,
                                    (uint8_t)AppleBcmBtPreconditionNone, mask,
                                    bootstage, rtiStatus);
    BT_LOG(DPFLTR_INFO_LEVEL,
          "stage=start-path %hs windows=0x%02lx/0x%02x bootstage=0x%lx "
          "rti=0x%lx\n",
          AppleBcmBtStartPathName(Context->StartPath), mask,
          APPLE_BCM_BT_CONFIG_WINDOW_ALL, bootstage, rtiStatus);
    AppleBcmBtPersistTelemetry(Context);
}

static NTSTATUS
AppleBcmBtProgramConfigWindows(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    APPLE_BCM_BT_CONFIG_WINDOWS windows;
    ULONG subsystemControl;
    NTSTATUS status;

    AppleBcmBt4388GetConfigWindows(&windows);

    /*
     * CLEARED FIRST, SET ONLY ON THE SUCCESSFUL RETURN.
     *
     * This function is re-entered on every PrepareHardware and after every
     * reset, and a half-programmed window set is exactly the state in which
     * BAR0 is inside its aperture and dead. Clearing here means a failure
     * anywhere below leaves every subsequent BAR access refused with
     * AppleBcmBtBarRefusalWindowNotProgrammed rather than issued into a window
     * whose decode nobody established.
     */
    Context->VendorWindowsProgrammed = FALSE;

    status = AppleBcmBtConfigWrite32(Context, 0x80, windows.Bar0Window1);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmBtConfigWrite32(Context, 0x70, windows.Bar0Window2);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmBtConfigWrite32(Context, 0x74, windows.Core2Window1);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmBtConfigWrite32(Context, 0x78, windows.Core2Window2);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmBtConfigWrite32(Context, 0x84, windows.Bar2Window);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleBcmBtConfigRead32(Context, 0x88, &subsystemControl);
    if (!NT_SUCCESS(status))
        return status;
    subsystemControl = AppleBcmBt4388ApplySubsystemControl(subsystemControl);
    status = AppleBcmBtConfigWrite32(Context, 0x88, subsystemControl);
    if (!NT_SUCCESS(status))
        return status;

    /* Every window is programmed and acknowledged by configuration space --
     * which is answered by the host bridge and cannot itself abort -- so the
     * apertures are now as live as this driver can establish without touching
     * them. This is the ONLY place this flag is set. */
    Context->VendorWindowsProgrammed = TRUE;
    BT_LOG(DPFLTR_INFO_LEVEL, "%s",
          "stage=config-windows programmed; BAR0/BAR2 accesses are unblocked "
          "from here and were refused before it\n");
    return STATUS_SUCCESS;
}

/*
 * Anchor the host-testable copies of these constants against the WDK's own
 * definitions rather than trusting that they were typed correctly. Core.h
 * cannot include ntddk.h (it has to build on the host), so this is the only
 * place the two can be compared.
 */
C_ASSERT(APPLE_BCM_BT_CMD_MEMORY_SPACE == PCI_ENABLE_MEMORY_SPACE);
C_ASSERT(APPLE_BCM_BT_CMD_BUS_MASTER == PCI_ENABLE_BUS_MASTER);

static VOID
AppleBcmBtStallMs(ULONG Milliseconds)
{
    LARGE_INTEGER interval;

    interval.QuadPart = -((LONGLONG)Milliseconds * 10 * 1000);
    (VOID) KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/*
 * Read-only: is the function still answering configuration cycles at all?
 *
 * This is the observable that matters after any reset. A function that has
 * fallen off the bus reads 0xffffffff for its vendor/device id -- which is
 * exactly what physical ECAM showed for BOTH 14e4:4434 (fn0) and 14e4:5f72
 * (fn1) after a raw Initiate FLR was issued on this part, with the parent
 * root port still healthy at command=0x407 and the link still trained. So
 * this check is not theoretical: it is the measured failure signature, and it
 * has to be caught here rather than three lines later at the first BAR read.
 */
static NTSTATUS
AppleBcmBtVerifyFunctionPresent(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                                PCSTR Where)
{
    ULONG identity = 0xffffffffu;
    NTSTATUS status;

    status = AppleBcmBtConfigRead32(Context, APPLE_BCM_BT_CFG_VENDOR_DEVICE,
                                    &identity);
    if (!NT_SUCCESS(status) || AppleBcmBtConfigReadIsAllOnes(identity)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=%hs THE FUNCTION IS OFF THE BUS: config dword 0x00 reads "
              "0x%08lx (status 0x%08lx), expected 0x%08lx. Both functions of "
              "this combo part die together, so Wi-Fi is gone too, and only a "
              "link reset (PERST) brings them back. Failing the start\n",
              Where, identity, status,
              Context->Variant != NULL
                  ? ((ULONG)Context->Variant->PciDeviceId << 16) | 0x14e4u
                  : 0u);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (Context->Variant != NULL &&
        identity != (((ULONG)Context->Variant->PciDeviceId << 16) | 0x14e4u)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=%hs config dword 0x00 reads 0x%08lx, expected 0x%08lx; "
              "this is not the same function\n",
              Where, identity,
              ((ULONG)Context->Variant->PciDeviceId << 16) | 0x14e4u);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    return STATUS_SUCCESS;
}

/*
 * Last gate before any memory-mapped register access.
 *
 * Reading a BAR while COMMAND.MEMORY_SPACE is clear is not a recoverable
 * error on this platform: the transaction is completed as an Unsupported
 * Request and the CPU takes a synchronous external abort with no handler.
 * There is no way to detect it after the fact, so it has to be detected
 * before -- and one 32-bit configuration read is a negligible price for
 * turning an unrecoverable bugcheck into a logged, failed start.
 *
 * One repair is permitted before failing closed because pci.sys owns the
 * command register and may legitimately have left memory decode disabled
 * across a stop/start transition.
 */
static NTSTATUS
AppleBcmBtEnsureMemoryDecodeEnabled(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                                    PCSTR Where)
{
    ULONG command = 0;
    ULONG repaired;
    NTSTATUS status;

    if (!Context->BusInterfaceAcquired)
        return STATUS_SUCCESS;

    status = AppleBcmBtConfigRead32(Context, APPLE_BCM_BT_CFG_COMMAND,
                                    &command);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=%hs cannot read COMMAND (0x%08lx); refusing to touch a "
              "BAR without knowing whether the function decodes it\n",
              Where, status);
        return status;
    }
    if (AppleBcmBtConfigReadIsAllOnes(command)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=%hs COMMAND reads all-ones: the function is gone or "
              "still in reset\n",
              Where);
        AppleBcmBtTelemetrySetStartPathPrecondition(
            &Context->Telemetry, (uint8_t)AppleBcmBtPreconditionDecodeOff);
        return STATUS_DEVICE_NOT_READY;
    }
    if (AppleBcmBtCommandEnablesMemoryDecode(command))
        return STATUS_SUCCESS;

    BT_LOG(DPFLTR_ERROR_LEVEL,
          "stage=%hs COMMAND=0x%04lx has MEMORY_SPACE CLEAR. A BAR read from "
          "here would be an Unsupported Request and an unhandled synchronous "
          "external abort. Something reset or reprogrammed this function "
          "after the PCI bus driver enabled its decodes -- attempting one "
          "repair\n",
          Where, command & 0xffffu);

    repaired = (ULONG)AppleBcmBtCommandWithMemoryDecode((uint32_t)command);
    (VOID) AppleBcmBtConfigWrite32(Context, APPLE_BCM_BT_CFG_COMMAND,
                                   repaired);

    status = AppleBcmBtConfigRead32(Context, APPLE_BCM_BT_CFG_COMMAND,
                                    &command);
    if (!NT_SUCCESS(status) ||
        !AppleBcmBtCommandEnablesMemoryDecode(command)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=%hs the repair did not take (COMMAND=0x%04lx, "
              "status=0x%08lx). Failing the start instead of bugchecking\n",
              Where, command & 0xffffu, status);
        AppleBcmBtTelemetrySetStartPathPrecondition(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtPreconditionDecodeRepairFailed);
        return STATUS_DEVICE_NOT_READY;
    }

    BT_LOG(DPFLTR_WARNING_LEVEL,
          "stage=%hs COMMAND repaired to 0x%04lx. This should not have been "
          "necessary; whatever cleared it is a real bug and this line is the "
          "evidence\n",
          Where, command & 0xffffu);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmBtReadOtp(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    UCHAR raw[APPLE_BCM_BT_OTP_SIZE];

    /*
     * The OTP window is per-variant (hci_bcm4377.c bcm4377_hw.otp_offset:
     * 0x415c on BCM4388, 0x413c on BCM4387, 0x4120 on 4377/4378), so it comes
     * from the variant this function was identified as, not from a constant.
     * The whole 0xe0-byte range is planned once, before the first byte is
     * read: a byte-at-a-time read that walks off the end of BAR0 is exactly as
     * fatal as a dword one.
     */
    if (Context->Variant == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (!AppleBcmBtBar0ReadBytes(Context, Context->Variant->OtpOffset, raw,
                                 (ULONG)sizeof(raw)))
        return AppleBcmBtBarRefusalStatus();
    if (!AppleBcmBtParseOtp(raw, sizeof(raw), &Context->Otp)) {
        BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
              "OTP TLV parse failed: no valid SYS_VENDOR entry with both "
              "stepping ('s=') and vendor ('V=') tokens\n");
        return STATUS_DEVICE_DATA_ERROR;
    }
    Context->OtpValid = TRUE;
    BT_LOG(DPFLTR_INFO_LEVEL, "OTP parsed: stepping=%s vendor=%s\n",
          Context->Otp.Stepping, Context->Otp.Vendor);

    /*
     * Cross-check OTP against silicon identity.
     *
     * A live J414s reads ChipCommon chipid == 0x10044388 (chip 0x4388,
     * revision 4), which is BCM4388 **C0**. This driver does not read chipid
     * itself -- doing so needs the BAR0 backplane window repointed at
     * SI_ENUM_BASE, and the Wi-Fi function already owns that discovery -- so
     * the silicon revision is treated as the known-good expectation and only a
     * CONTRADICTION is acted on.
     *
     * The asymmetry matters: per drivers/AppleBcmWifi/README.md section 2.4 the
     * Tokara C0 firmware package is complete on this machine while B0 is
     * missing its `.ptb` entirely. An OTP read claiming B0 would therefore send
     * firmware resolution down a path that cannot be satisfied, so it is worth
     * a loud line rather than silent trust. Not fatal here: the manifest's own
     * OTP provenance check is the authority on whether a usable package exists.
     */
    if (!AppleBcmBtSteppingAgreesWithSilicon(Context->Otp.Stepping, 'C')) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "OTP reports stepping '%s' but J414s silicon identifies as "
              "BCM4388 C0 (ChipCommon chipid 0x10044388, revision 4). These "
              "disagree. If firmware resolution now fails naming a missing "
              "'.ptb', this disagreement is why -- B0 has no Tokara PTB in "
              "this machine's macOS store. Do not 'fix' this by trusting OTP\n",
              Context->Otp.Stepping);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmBtReadFileFully(PCUNICODE_STRING Path, PVOID *Buffer, PULONG Length)
{
    OBJECT_ATTRIBUTES objectAttributes;
    IO_STATUS_BLOCK ioStatus;
    HANDLE fileHandle;
    FILE_STANDARD_INFORMATION info;
    PVOID data;
    NTSTATUS status;

    InitializeObjectAttributes(&objectAttributes, (PUNICODE_STRING)Path,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL,
                               NULL);
    status = ZwCreateFile(&fileHandle, GENERIC_READ | SYNCHRONIZE,
                          &objectAttributes, &ioStatus, NULL, 0,
                          FILE_SHARE_READ, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT |
                              FILE_NON_DIRECTORY_FILE,
                          NULL, 0);
    if (!NT_SUCCESS(status))
        return status;

    status = ZwQueryInformationFile(fileHandle, &ioStatus, &info,
                                    sizeof(info), FileStandardInformation);
    if (!NT_SUCCESS(status) || info.EndOfFile.QuadPart <= 0 ||
        info.EndOfFile.QuadPart > (16 * 1024 * 1024)) {
        ZwClose(fileHandle);
        return NT_SUCCESS(status) ? STATUS_FILE_TOO_LARGE : status;
    }

    data = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                           (SIZE_T)info.EndOfFile.QuadPart,
                           APPLE_BCM_BT_POOL_TAG);
    if (data == NULL) {
        ZwClose(fileHandle);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = ZwReadFile(fileHandle, NULL, NULL, NULL, &ioStatus, data,
                        (ULONG)info.EndOfFile.QuadPart, NULL, NULL);
    ZwClose(fileHandle);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(data, APPLE_BCM_BT_POOL_TAG);
        return status;
    }

    *Buffer = data;
    *Length = (ULONG)ioStatus.Information;
    return STATUS_SUCCESS;
}

static BOOLEAN
AppleBcmBtEndsWithBackslash(PCUNICODE_STRING String)
{
    return (BOOLEAN)(String->Length >= sizeof(WCHAR) &&
                     String->Buffer[String->Length / sizeof(WCHAR) - 1] ==
                         L'\\');
}

/*
 * Builds the object-manager path a manifest entry names.
 *
 * THIS USED TO BE A BARE CONCATENATION WITH NO SEPARATOR, AND IT COULD NOT
 * OPEN EITHER OF THE TWO MANIFEST SHAPES THAT EXIST.
 *
 * MEASURED 2026-07-31 on the J414s. Two generators produce schema-2
 * manifests, and both are legitimate:
 *
 *   - tools/stage-j414s-wireless-firmware.py `resolve` writes each "path" as a
 *     BARE FILENAME, because its offline validator resolves paths under the
 *     package root. Appending "tokara.trx" to "\??\C:\NTASI\wireless" with no
 *     separator yields "\??\C:\NTASI\wirelesstokara.trx".
 *   - tools/make-j414s-wireless-device-manifest.py rewrites each "path" to an
 *     ABSOLUTE NT path, because AppleBcmWifi hands the field straight to
 *     ZwCreateFile with no base directory. Appending that to the same
 *     directory yields "\??\C:\NTASI\wireless\??\C:\NTASI\wireless\<name>".
 *
 * The second shape is the one actually staged on this machine. Neither string
 * names a file, so every role's open failed, FirmwareVerified stayed FALSE,
 * and bring-up stopped at the firmware gate. Both shapes are now handled by
 * asking the entry which one it is.
 */
static NTSTATUS
AppleBcmBtBuildBlobPath(PCUNICODE_STRING DirectoryPath,
                        const APPLE_BCM_BT_MANIFEST_ENTRY *Entry,
                        PUNICODE_STRING FullPath)
{
    DECLARE_CONST_UNICODE_STRING(separator, L"\\");
    ANSI_STRING entryAnsi;
    UNICODE_STRING entryUnicode;
    NTSTATUS status;

    RtlInitAnsiString(&entryAnsi, (PCSZ)Entry->Path);
    status = RtlAnsiStringToUnicodeString(&entryUnicode, &entryAnsi, TRUE);
    if (!NT_SUCCESS(status))
        return status;

    FullPath->Length = 0;
    if (AppleBcmBtManifestPathIsAbsolute(Entry->Path)) {
        status = RtlAppendUnicodeStringToString(FullPath, &entryUnicode);
    } else {
        status = RtlAppendUnicodeStringToString(FullPath, DirectoryPath);
        if (NT_SUCCESS(status) && !AppleBcmBtEndsWithBackslash(DirectoryPath) &&
            Entry->Path[0] != '\\')
            status = RtlAppendUnicodeStringToString(FullPath,
                                                    &separator);
        if (NT_SUCCESS(status))
            status = RtlAppendUnicodeStringToString(FullPath, &entryUnicode);
    }
    RtlFreeUnicodeString(&entryUnicode);
    return status;
}

static NTSTATUS
AppleBcmBtVerifyManifestEntry(PCUNICODE_STRING DirectoryPath,
                              const APPLE_BCM_BT_MANIFEST_ENTRY *Entry,
                              const char *RoleName)
{
    WCHAR pathBuffer[APPLE_BCM_BT_MANIFEST_PATH_MAX + 32];
    UNICODE_STRING fullPath;
    PVOID data = NULL;
    ULONG length = 0;
    NTSTATUS status;

    RtlZeroMemory(pathBuffer, sizeof(pathBuffer));
    fullPath.Buffer = pathBuffer;
    fullPath.MaximumLength = sizeof(pathBuffer);
    fullPath.Length = 0;
    status = AppleBcmBtBuildBlobPath(DirectoryPath, Entry, &fullPath);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "manifest role '%hs' path could not be built: 0x%x\n", RoleName,
              status);
        return status;
    }
    BT_LOG(DPFLTR_INFO_LEVEL, "manifest role '%hs' resolves to %wZ\n", RoleName,
          &fullPath);

    status = AppleBcmBtReadFileFully(&fullPath, &data, &length);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "manifest role '%hs' file open/read failed: 0x%x\n", RoleName,
              status);
        return status;
    }

    if (!AppleBcmBtVerifyBlobSha256((const uint8_t *)data, length,
                                    Entry->Sha256Hex)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "manifest role '%hs' SHA-256 mismatch; refusing to use it\n",
              RoleName);
        ExFreePoolWithTag(data, APPLE_BCM_BT_POOL_TAG);
        return STATUS_IMAGE_CHECKSUM_MISMATCH;
    }

    BT_LOG(DPFLTR_INFO_LEVEL,
          "manifest role '%hs' verified (%lu bytes, SHA-256 OK)\n", RoleName,
          length);
    ExFreePoolWithTag(data, APPLE_BCM_BT_POOL_TAG);
    return STATUS_SUCCESS;
}

/*
 * THE ONE PLACE "FirmwarePackagePath" IS TURNED INTO AN OPENABLE DIRECTORY.
 *
 * Reads the value from the DRIVER SOFTWARE key (PLUGPLAY_REGKEY_DRIVER -- the
 * .HW sections write the device hardware key, which this driver never reads;
 * see [Device_FirmwarePolicy] in AppleBcmBluetooth.inx), then TRIMS and
 * CLASSIFIES it before any caller is allowed to splice a filename onto it.
 *
 * WHY A SHARED HELPER, AND WHY TRIMMING AT ALL.
 *
 * This driver is the only consumer in the wireless pair that CONCATENATES onto
 * a registry-supplied path. AppleBcmWifi reads a complete file path and hands
 * it to ZwCreateFile verbatim (AppleBcmWifiLoadManifest in
 * drivers/AppleBcmWifi/AppleBcmWifi.c:537-575); this driver reads a DIRECTORY
 * and builds "<directory>\manifest.json", "<directory>\<role>" itself. Every
 * defect below is therefore Bluetooth-specific, which is exactly the asymmetry
 * that lets one correctly staged package load for Wi-Fi and fail for
 * Bluetooth. Three call sites needed the value (manifest resolution, the
 * firmware read in D0Entry, and the calibration/PTB send), each had its own
 * copy of the read, and each would have had to repeat the same three checks --
 * so they share this instead.
 *
 * The three properties that are NOT guaranteed, with the evidence, are
 * enumerated in AppleBcmBluetoothManifest.h above
 * AppleBcmBtNormalizePackageDirectory. The one that matters most: whether the
 * UNICODE_STRING WdfRegistryQueryString/WdfStringGetUnicodeString yields has
 * the REG_SZ terminator INSIDE its Length is not stated by the API contract.
 * The KMDF 1.33 header this driver builds against declares only the prototype
 * (wdk-arm64-26100.6584/.../wdf/kmdf/1.33/wdfregistry.h:434-465); the
 * behaviour lives in Wdf01000.sys. If the terminator IS included, then every
 * manifest path this driver has ever built was
 * "\??\C:\NTASI\wireless<NUL>\manifest.json", which the object manager cannot
 * resolve -- and which the previous `BT_LOG("FirmwarePackagePath = %wZ")` line
 * could not reveal, because %wZ stops at the NUL and renders the broken name
 * identically to the correct one. That is why the RAW length is measured,
 * logged AND persisted rather than only printed: "\??\C:\NTASI\wireless" is 21
 * code units, so a reported 22 is the terminator, decidable offline from the
 * telemetry record alone.
 *
 * On failure *Failure carries the matching
 * APPLE_BCM_BT_TELEMETRY_MANIFEST_FAILURE code, so the caller can persist a
 * cause rather than a bare status.
 */
static NTSTATUS
AppleBcmBtQueryPackageDirectory(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                                WCHAR *Buffer, ULONG BufferBytes,
                                PUNICODE_STRING Out, PUSHORT RawChars,
                                uint8_t *Flags, uint8_t *Failure)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"FirmwarePackagePath");
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFKEY key;
    WDFSTRING directoryString;
    UNICODE_STRING directory;
    size_t trimmedChars;
    NTSTATUS status;

    *RawChars = 0;
    *Flags = 0;
    *Failure = (uint8_t)AppleBcmBtManifestFailureNone;
    Out->Buffer = Buffer;
    Out->Length = 0;
    Out->MaximumLength = (USHORT)BufferBytes;
    RtlZeroMemory(Buffer, BufferBytes);

    status = WdfDeviceOpenRegistryKey(Context->Device, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_READ, WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_WARNING_LEVEL,
              "cannot open driver software key to look up "
              "FirmwarePackagePath: 0x%x\n",
              status);
        *Failure = (uint8_t)AppleBcmBtManifestFailureDriverKeyUnreadable;
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Context->Device;
    status = WdfStringCreate(NULL, &attributes, &directoryString);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "WdfStringCreate failed (0x%x); the driver software key opened "
              "fine, so this is pool exhaustion and NOT a missing "
              "FirmwarePackagePath\n",
              status);
        WdfRegistryClose(key);
        *Failure = (uint8_t)AppleBcmBtManifestFailureStringObject;
        return status;
    }

    status = WdfRegistryQueryString(key, &valueName, directoryString);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_INFO_LEVEL,
              "no FirmwarePackagePath on the driver software key (0x%x); "
              "firmware bring-up stays blocked until a captured package is "
              "staged and the value is set to its directory in NT form, e.g. "
              "\"\\??\\C:\\NTASI\\wireless\"\n",
              status);
        WdfObjectDelete(directoryString);
        *Failure = (uint8_t)AppleBcmBtManifestFailurePathNotConfigured;
        return status;
    }

    WdfStringGetUnicodeString(directoryString, &directory);
    *RawChars = (USHORT)(directory.Length / sizeof(WCHAR));
    if (directory.Length > (BufferBytes - sizeof(WCHAR))) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "FirmwarePackagePath is %u code units, over the %u this driver "
              "can hold; refusing to truncate a path\n",
              (ULONG)*RawChars,
              (ULONG)((BufferBytes / sizeof(WCHAR)) - 1u));
        WdfObjectDelete(directoryString);
        *Failure = (uint8_t)AppleBcmBtManifestFailurePathTooLong;
        return STATUS_NAME_TOO_LONG;
    }
    if (directory.Length != 0)
        RtlCopyMemory(Buffer, directory.Buffer, directory.Length);
    WdfObjectDelete(directoryString);

    trimmedChars = AppleBcmBtNormalizePackageDirectory((uint16_t *)Buffer,
                                                       *RawChars, Flags);
    Out->Length = (USHORT)(trimmedChars * sizeof(WCHAR));

    BT_LOG(DPFLTR_INFO_LEVEL,
          "FirmwarePackagePath = %wZ (WDF reported %u code units, %u after "
          "trimming; trailing-NUL=%u trailing-separator=%u nt-object-form=%u). "
          "A reported length greater than the printed one means KMDF included "
          "the REG_SZ terminator, and every joined path before this build "
          "carried an embedded NUL\n",
          Out, (ULONG)*RawChars, (ULONG)trimmedChars,
          (*Flags & AppleBcmBtPackagePathFlagTrailingNulTrimmed) ? 1u : 0u,
          (*Flags & AppleBcmBtPackagePathFlagTrailingSeparatorTrimmed) ? 1u
                                                                      : 0u,
          (*Flags & AppleBcmBtPackagePathFlagNtObjectForm) ? 1u : 0u);

    if ((*Flags & AppleBcmBtPackagePathFlagEmpty) != 0) {
        BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
              "FirmwarePackagePath exists on the driver software key but is "
              "empty once trailing NULs and separators are removed. This is "
              "NOT the same state as 'no package staged': the value is there, "
              "so whatever wrote it wrote nothing into it\n");
        *Failure = (uint8_t)AppleBcmBtManifestFailurePathEmpty;
        return STATUS_OBJECT_NAME_INVALID;
    }

    if ((*Flags & AppleBcmBtPackagePathFlagNtObjectForm) == 0) {
        /*
         * ZwCreateFile is called with no RootDirectory, so a relative or
         * Win32-form name can never open. Naming that here is the whole point:
         * "C:\NTASI\wireless" is the directory
         * tools/make-j414s-wireless-device-manifest.py's own install .cmd
         * copies the payload into, so it is the form an operator will type,
         * and it used to die inside ZwCreateFile as an unexplained status.
         */
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "FirmwarePackagePath = %wZ is not an NT object-manager path. "
              "This driver opens files with ZwCreateFile and no base "
              "directory, so it must start \"\\??\\\" or \"\\Device\\\" -- the "
              "Win32 form \"C:\\NTASI\\wireless\" cannot be opened from kernel "
              "mode and is the most likely mistake here. Expected value: "
              "\"\\??\\C:\\NTASI\\wireless\"\n",
              Out);
        *Failure = (uint8_t)AppleBcmBtManifestFailurePathNotNtForm;
        return STATUS_OBJECT_PATH_SYNTAX_BAD;
    }

    return STATUS_SUCCESS;
}

/*
 * Resolves and verifies the firmware/PTB/calibration package produced
 * offline by tools/stage-j414s-wireless-firmware.py resolve (schema_version
 * 2). This is the "consumer" side of the manifest contract: capturing OTP
 * and calibration blobs on real hardware is explicitly not this driver's
 * job. The registry value below is deliberately absent by default, so the
 * common, honest state today is "no manifest configured", not a failure.
 */
static NTSTATUS
AppleBcmBtResolveFirmwareManifest(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    static const struct {
        const char *Name;
        UCHAR Role;
        size_t EntryOffset;
    } kRoles[] = {
        { "bluetooth_firmware", (UCHAR)AppleBcmBtManifestRoleFirmware,
          FIELD_OFFSET(APPLE_BCM_BT_MANIFEST, Firmware) },
        { "bluetooth_ptb", (UCHAR)AppleBcmBtManifestRolePtb,
          FIELD_OFFSET(APPLE_BCM_BT_MANIFEST, Ptb) },
        { "bluetooth_taurus_bf_calibration",
          (UCHAR)AppleBcmBtManifestRoleBfCalibration,
          FIELD_OFFSET(APPLE_BCM_BT_MANIFEST, BeamformingCalibration) },
        { "bluetooth_taurus_calibration",
          (UCHAR)AppleBcmBtManifestRoleCalibration,
          FIELD_OFFSET(APPLE_BCM_BT_MANIFEST, Calibration) },
    };
    DECLARE_CONST_UNICODE_STRING(manifestName, L"\\manifest.json");
    APPLE_BCM_BT_MANIFEST_REJECT reject;
    /* The trimmed, validated directory every join below is built from. Never
     * the raw registry string: see AppleBcmBtQueryPackageDirectory for why it
     * cannot be trusted to be splice-ready. */
    WCHAR directoryBuffer[APPLE_BCM_BT_MANIFEST_PATH_MAX];
    UNICODE_STRING packageDirectory;
    USHORT rawDirectoryChars = 0;
    uint8_t pathFlags = 0;
    uint8_t pathFailure = (uint8_t)AppleBcmBtManifestFailureNone;
    WCHAR manifestPathBuffer[512];
    UNICODE_STRING manifestPath;
    PVOID manifestData = NULL;
    ULONG manifestLength = 0;
    ULONG role;
    NTSTATUS status;

    RtlZeroMemory(&reject, sizeof(reject));

    status = AppleBcmBtQueryPackageDirectory(
        Context, directoryBuffer, sizeof(directoryBuffer), &packageDirectory,
        &rawDirectoryChars, &pathFlags, &pathFailure);
    /* Recorded whether or not the read succeeded: the raw length and the trim
     * flags are the evidence that answers "was the registry value the
     * problem", and they must survive a failure return. */
    AppleBcmBtTelemetrySetManifestPath(&Context->Telemetry, rawDirectoryChars,
                                       pathFlags);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtTelemetrySetManifestFailure(&Context->Telemetry, pathFailure,
                                              0, 0, (uint32_t)status);
        return status;
    }

    RtlZeroMemory(manifestPathBuffer, sizeof(manifestPathBuffer));
    manifestPath.Buffer = manifestPathBuffer;
    manifestPath.MaximumLength = sizeof(manifestPathBuffer);
    manifestPath.Length = 0;
    status = RtlAppendUnicodeStringToString(&manifestPath, &packageDirectory);
    if (NT_SUCCESS(status))
        status = RtlAppendUnicodeStringToString(&manifestPath, &manifestName);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "FirmwarePackagePath is too long to append \\manifest.json to: "
              "0x%x\n", status);
        AppleBcmBtTelemetrySetManifestFailure(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtManifestFailurePathTooLong, 0, 0,
            (uint32_t)status);
        return status;
    }

    status = AppleBcmBtReadFileFully(&manifestPath, &manifestData,
                                     &manifestLength);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "manifest.json open/read failed: 0x%x (%wZ, %u code units). The "
              "directory came from FirmwarePackagePath and is NT-form and "
              "trimmed, so this status is about the FILE: 0xC0000034 means no "
              "manifest.json is staged there, 0xC000003A means the directory "
              "itself does not exist\n",
              status, &manifestPath,
              (ULONG)(manifestPath.Length / sizeof(WCHAR)));
        AppleBcmBtTelemetrySetManifestFailure(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtManifestFailureManifestUnreadable, 0, 0,
            (uint32_t)status);
        return status;
    }

    if (!AppleBcmBtParseManifestEx((const char *)manifestData, manifestLength,
                                   &Context->Manifest, &reject)) {
        /*
         * Names the exact check that failed. "failed schema_version==2
         * validation" was true of five different defects at once, and telling
         * them apart cost a full offline audit of the parser against the
         * staged bytes.
         */
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "manifest.json rejected: reason=%u role=%hs -- %hs\n",
              (ULONG)reject.Reason,
              AppleBcmBtManifestRoleName(reject.Role),
              AppleBcmBtManifestRejectReasonName(reject.Reason));
        ExFreePoolWithTag(manifestData, APPLE_BCM_BT_POOL_TAG);
        AppleBcmBtTelemetrySetManifestFailure(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtManifestFailureSchemaRejected, reject.Role,
            reject.Reason, (uint32_t)STATUS_OBJECT_TYPE_MISMATCH);
        return STATUS_OBJECT_TYPE_MISMATCH;
    }
    ExFreePoolWithTag(manifestData, APPLE_BCM_BT_POOL_TAG);

    if (!Context->OtpValid ||
        !AppleBcmBtManifestMatchesOtp(&Context->Manifest, Context->Otp.Stepping,
                                      Context->Otp.Vendor)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "manifest OTP (stepping=%s vendor=%s) does not match this "
              "unit's live OTP (stepping=%s vendor=%s); refusing a manifest "
              "resolved for a different device\n",
              Context->Manifest.OtpStepping, Context->Manifest.OtpVendor,
              Context->OtpValid ? Context->Otp.Stepping : "?",
              Context->OtpValid ? Context->Otp.Vendor : "?");
        AppleBcmBtTelemetrySetManifestFailure(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtManifestFailureOtpMismatch, 0, 0,
            (uint32_t)STATUS_DEVICE_CONFIGURATION_ERROR);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->ManifestResolved = TRUE;
    if (!AppleBcmBtReadLiveAdtBoardType(Context->BoardType,
                                        sizeof(Context->BoardType))) {
        if (Context->Manifest.BoardType[0] != '\0') {
            size_t btLen = strlen(Context->Manifest.BoardType);
            if (btLen >= sizeof(Context->BoardType))
                btLen = sizeof(Context->BoardType) - 1u;
            RtlCopyMemory(Context->BoardType, Context->Manifest.BoardType,
                          btLen);
            Context->BoardType[btLen] = '\0';
        } else {
            size_t defLen = sizeof(APPLE_BCM_BT_BOARD_TYPE) - 1u;
            if (defLen >= sizeof(Context->BoardType))
                defLen = sizeof(Context->BoardType) - 1u;
            RtlCopyMemory(Context->BoardType, APPLE_BCM_BT_BOARD_TYPE, defLen);
            Context->BoardType[defLen] = '\0';
        }
    }
    BT_LOG(DPFLTR_INFO_LEVEL,
          "manifest.json parsed and OTP provenance verified (board=%hs)\n",
          Context->BoardType);

    status = STATUS_SUCCESS;
    for (role = 0; role < RTL_NUMBER_OF(kRoles); role++) {
        const APPLE_BCM_BT_MANIFEST_ENTRY *entry =
            (const APPLE_BCM_BT_MANIFEST_ENTRY *)(const void *)
                ((const char *)&Context->Manifest + kRoles[role].EntryOffset);

        status = AppleBcmBtVerifyManifestEntry(&packageDirectory, entry,
                                               kRoles[role].Name);
        if (!NT_SUCCESS(status)) {
            AppleBcmBtTelemetrySetManifestFailure(
                &Context->Telemetry,
                status == STATUS_IMAGE_CHECKSUM_MISMATCH
                    ? (uint8_t)AppleBcmBtManifestFailureBlobSha256
                    : (uint8_t)AppleBcmBtManifestFailureBlobUnreadable,
                kRoles[role].Role, 0, (uint32_t)status);
            break;
        }
    }


    Context->FirmwareVerified = NT_SUCCESS(status);
    if (Context->FirmwareVerified) {
        AppleBcmBtTelemetrySetManifestFailure(
            &Context->Telemetry, (uint8_t)AppleBcmBtManifestFailureNone, 0, 0,
            (uint32_t)STATUS_SUCCESS);
        BT_LOG(DPFLTR_INFO_LEVEL, "%s",
              "all four firmware/PTB/calibration blobs verified against the "
              "manifest's SHA-256 pins\n");
    }
    return status;
}

/* ------------------------------------------------------------------ *
 * Interrupt handling
 *
 * THE STATUS/MASK/ACK QUESTION IS ANSWERED, AND THE ANSWER IS "THERE IS NO
 * SUCH REGISTER".
 *
 * drivers/AppleBcmWifi/README.md gate 6 asks for "a measured
 * per-function status source [that] must let the ISR positively identify,
 * mask, and acknowledge its own interrupt", and forbids copying an offset
 * from a related chip. The authoritative Linux driver states outright that no
 * such register is known for ANY chip in this family, and that this is why it
 * refuses to use line-based interrupts at all:
 *
 *   "Legacy interrupts result in an IRQ storm because we don't know where
 *    the interrupt mask and status registers for these chips are.
 *    MSIs are acked automatically instead."
 *      -- hci_bcm4377.c:2353-2357, immediately above
 *         pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI) at :2358
 *
 * So the correct, evidence-based design is not to invent a status register but
 * to require a message-signaled interrupt, which:
 *   - is not shared, so any message we receive is unambiguously ours
 *     (identification), and
 *   - is acknowledged by its own delivery, needing no device write
 *     (acknowledgement).
 * Masking is handled by WDF's own interrupt object around the DPC.
 *
 * AppleBcmBtPrepareHardwarePhysical therefore REFUSES a non-message-signaled
 * interrupt resource rather than connecting to it and storming.
 *
 * The ISR itself carries no device access at all: bcm4377_irq()
 * (hci_bcm4377.c:838-867) reads BOOTSTAGE/RTI_STATUS and then polls every
 * completion ring in host memory, which is DPC-level work. Doing it at DIRQL
 * would hold the interrupt lock across a firmware-visible shared-memory scan
 * for no benefit, so the ISR only counts the message and queues the DPC.
 * ------------------------------------------------------------------ */

/*
 * Drain every completion ring and route each entry. The ONE consumer of
 * completion-ring indices, shared by the DPC and by AppleBcmBtWaitRouted's
 * bounded poll fallback, always under InterruptLock.
 *
 * This unification is what closes the race that was previously documented here
 * as a known gap: AppleBcmBtSendControl and AppleBcmBtSendHciCommand used to
 * consume rings 0/1/2 themselves with only a memory barrier, which was safe
 * solely because the physical (interrupt-bearing) path was unreachable. It is
 * reachable now, so the senders no longer touch completion indices at all --
 * they arm a routed slot and wait, exactly as hci_bcm4377.c's per-message
 * completion routing does.
 */
/*
 * Return one credit to a device->host transfer ring.
 *
 * A D2H transfer ring is a pool of buffers the HOST lends to the controller;
 * its head is the number of buffers currently lent. Ring creation lends 15
 * (head = 0xf, hci_bcm4377.c:1088-1096, mirrored at AppleBcmBtCreateRings),
 * and every delivered frame consumes one. hci_bcm4377.c gives the credit back
 * at the end of bcm4377_handle_event, unconditionally, on every path
 * including the ones that drop the frame:
 *
 *     head = le16_to_cpu(ring_state->xfer_ring_head[ring->ring_id]);
 *     head = (head + 1) % ring->n_entries;
 *     ring_state->xfer_ring_head[ring->ring_id] = cpu_to_le16(head);
 *     bcm4377_ring_doorbell(bcm4377, ring->doorbell, head);
 *          -- hci_bcm4377.c:694-700
 *
 * This driver never did. Bring-up needs only three inbound frames (the
 * Command Completes for HCI Reset, Read Local Version and Read BD_ADDR), so
 * bring-up would report success and the transport would then go permanently
 * silent after the fifteenth event -- "Bluetooth worked for a moment and then
 * died", with no error anywhere, which is an expensive shape to diagnose.
 */
static VOID
AppleBcmBtCreditD2hRing(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                        APPLE_BCM_BT_RING_STATE *State, UCHAR RingId)
{
    const APPLE_BCM_BT_TRANSFER_RING_CONFIG *config;
    USHORT head;

    if (RingId != AppleBcmBtHciD2H && RingId != AppleBcmBtAclD2H &&
        RingId != AppleBcmBtScoD2H)
        return;
    config = AppleBcmBtGetTransferRingConfig(RingId);
    if (config == NULL || config->EntryCount == 0 || Context->Bar0 == NULL)
        return;

    head = (USHORT)((State->TransferHead[RingId] + 1) % config->EntryCount);
    State->TransferHead[RingId] = head;
    AppleBcmDartArenaWriteBarrier();
    (VOID)AppleBcmBtBar0Write32(
        Context, APPLE_BCM_BT_BAR0_DOORBELL,
        AppleBcmBtEncodeDoorbell(config->Doorbell, head));
}

/*
 * Append one drained inbound event to the rolling trace. Called with
 * InterruptLock HELD, which is what makes the index and the timestamp
 * consistent with each other; the record itself is only touched at persist
 * time, on a PASSIVE_LEVEL thread.
 */
static VOID
AppleBcmBtTraceInboundEvent(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                            UCHAR EventCode, UCHAR Source, UCHAR Kind,
                            UCHAR Flags, USHORT BiasedOpcode,
                            USHORT ReportedLength, USHORT DeliveredLength,
                            USHORT PayloadSlot)
{
    ULONG slot = Context->TraceCount %
                 APPLE_BCM_BT_TRACE_DEPTH;
    LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
    ULONGLONG nowTicks = (ULONGLONG)now.QuadPart;
    APPLE_BCM_BT_TELEMETRY_EVENT_TRACE *entry = &Context->TraceEntries[slot];

    entry->DeltaUs = 0;
    if (Context->TraceLastQpc != 0)
        entry->DeltaUs = AppleBcmBtQpcDeltaMicroseconds(
            Context->TraceLastQpc, nowTicks, Context->PerformanceFrequency);
    Context->TraceLastQpc = nowTicks;
    entry->EventCode = EventCode;
    entry->Source = Source;
    entry->Kind = Kind;
    entry->Flags = Flags;
    entry->Opcode = BiasedOpcode;
    entry->ReportedLength = ReportedLength;
    entry->DeliveredLength = DeliveredLength;
    entry->PayloadSlot = PayloadSlot;
    /* Derived, never passed in: a truncation is the ONE fact in this entry
     * that must not depend on a caller remembering to flag it. */
    if (DeliveredLength < ReportedLength &&
        (Flags & APPLE_BCM_BT_TRACE_FLAG_ABSORBED) == 0)
        entry->Flags |= APPLE_BCM_BT_TRACE_FLAG_TRUNCATED;
    Context->TraceCount++;
}

/*
 * A completion this driver could not place. FIRST one is described, count
 * always rises -- same discipline as the BAR refusal block, and for the same
 * reason: the first one describes the state the device was actually in.
 */
static VOID
AppleBcmBtNoteMalformedCompletion(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                                  USHORT RingId, USHORT Length)
{
    if (InterlockedIncrement(&Context->MalformedCompletionCount) == 1) {
        (VOID)InterlockedExchange(&Context->MalformedCompletionRing,
                                  (LONG)RingId);
        (VOID)InterlockedExchange(&Context->MalformedCompletionLength,
                                  (LONG)Length);
    }
    BT_LOG(DPFLTR_ERROR_LEVEL,
          "inbound completion on transfer ring %u reports %u bytes, which "
          "matches no accepted shape; the frame is DROPPED rather than "
          "delivered from the wrong buffer\n",
          (ULONG)RingId, (ULONG)Length);
}

/*
 * WHAT WAS PUBLISHED, AND OUT OF WHICH COMPLETION RING.
 *
 * Called for every HCI event this driver hands to BthPort, from whichever ring
 * produced it. Two event codes are counted by name because they are the two
 * the Add-a-device modal alone can produce: 0x2f Extended Inquiry Result
 * (classic inquiry, once Write_Inquiry_Mode has selected extended results) and
 * 0x3e LE Meta (every LE advertising report a scan generates). A session in
 * which the modal was opened and both of these stayed zero says the inbound
 * path never carried the traffic the modal depends on; either one rising says
 * it did, and moves the question upstream of this driver.
 *
 * The ring id is stored BIASED BY ONE so that 0 means "no event published
 * yet". Completion ring 0 is a real ring, so an unbiased field could not tell
 * "the control ring delivered it" from "nothing has been delivered" -- the same
 * confusion BarRefusedBar was biased to avoid.
 */
static VOID
AppleBcmBtNoteEventPublished(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                             const UCHAR *Data, ULONG Length, UCHAR RingId,
                             UCHAR Flags)
{
    (VOID)InterlockedExchange(&Context->EventLastCompletionFlags, (LONG)Flags);
    (VOID)InterlockedExchange(&Context->EventLastCompletionRingBiased,
                              (LONG)RingId + 1);
    if (Length < APPLE_BCM_BT_HCI_EVENT_HEADER_SIZE || Data == NULL)
        return;
    if (Data[0] == APPLE_BCM_BT_HCI_EVENT_EXTENDED_INQUIRY_RESULT)
        (VOID)InterlockedIncrement(&Context->ExtendedInquiryResults);
    else if (Data[0] == APPLE_BCM_BT_HCI_EVENT_LE_META)
        (VOID)InterlockedIncrement(&Context->LeMetaEvents);
}

/*
 * NOTE A HOST COMMAND GOING OUT. Called for every IOCTL_BTHX_WRITE_HCI command,
 * i.e. exactly the population MaxCommandLatencyUs does not cover.
 *
 * ALSO the writer of the v17 host-opcode ring: the last 24 opcodes BthPort
 * issued, raw and in order, under the InterruptLock this function already
 * takes. The ring exists because the 0.22.0.0 Add-a-device investigation could
 * not answer the only question that mattered -- "did the click issue ANY
 * command?" -- from counters alone; a monotonic counter plus the ordered tail
 * answers it in one capture, including WHICH commands the click produced.
 */
static VOID
AppleBcmBtNoteHostCommandSent(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                              USHORT Opcode)
{
    ULONG index;
    BOOLEAN placed = FALSE;

    WdfSpinLockAcquire(Context->InterruptLock);
    Context->HostOpcodeRing[Context->HostOpcodeRingCounter %
                            APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH] = Opcode;
    /* Saturate rather than wrap: at 0xffffffff the (Counter-1) % DEPTH rule
     * would break on rollover, and "at least 4 billion commands" is an answer
     * no capture will ever need to improve on. */
    if (Context->HostOpcodeRingCounter != 0xffffffffu)
        Context->HostOpcodeRingCounter++;
    for (index = 0; index < APPLE_BCM_BT_HOST_COMMAND_SLOTS; index++) {
        if (Context->HostCommands[index].InUse == 0) {
            Context->HostCommands[index].InUse = 1;
            Context->HostCommands[index].Opcode = Opcode;
            Context->HostCommands[index].SentQpc = AppleBcmBtNowQpc(Context);
            placed = TRUE;
            break;
        }
    }
    WdfSpinLockRelease(Context->InterruptLock);

    if (!placed)
        (VOID)InterlockedIncrement(&Context->HostCommandSlotExhausted);
}

/*
 * NOTE THE SCAN-CONTROL SUBSET BY NAME, WITH ITS REQUEST SHAPE. Called at
 * IOCTL_BTHX_WRITE_HCI receipt, before transport acceptance, so a refused
 * command is still visible. The parameter offsets are the BTHX command frame
 * (opcode LE16, param length, params): 0x2041 carries Own_Address_Type,
 * Scanning_Filter_Policy, then Scanning_PHYs at Data[5]; 0x2042 and 0x200c
 * carry Enable at Data[3]. The PHYs byte is the load-bearing one: 0x04 set
 * would prove BthPort asked for Coded PHY DESPITE the 0.22.0.0 feature strip.
 */
static VOID
AppleBcmBtNoteLeScanCommand(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                            USHORT Opcode, const UCHAR *Data, ULONG Length)
{
    switch (AppleBcmBtClassifyLeScanOpcode(Opcode)) {
    case AppleBcmBtLeScanOpcodeExtParams:
        (VOID)InterlockedIncrement(&Context->LeExtScanParamCmds);
        if (Data != NULL && Length >= 6u)
            (VOID)InterlockedExchange(&Context->LeExtScanLastPhys,
                                      (LONG)Data[5]);
        break;
    case AppleBcmBtLeScanOpcodeExtEnable:
        (VOID)InterlockedIncrement(&Context->LeExtScanEnableCmds);
        /* Biased +1 into a byte-wide record field: saturate at 0xff so a
         * (nonsensical but possible) enable byte of 0xff cannot alias the
         * "never seen" zero after the fold's uint8_t cast. */
        if (Data != NULL && Length >= 4u)
            (VOID)InterlockedExchange(&Context->LeScanLastEnable,
                                      Data[3] >= 0xfeu ? 0xffL
                                                       : (LONG)Data[3] + 1);
        break;
    case AppleBcmBtLeScanOpcodeLegacyParams:
        (VOID)InterlockedIncrement(&Context->LeLegacyScanParamCmds);
        break;
    case AppleBcmBtLeScanOpcodeLegacyEnable:
        (VOID)InterlockedIncrement(&Context->LeLegacyScanEnableCmds);
        if (Data != NULL && Length >= 4u)
            (VOID)InterlockedExchange(&Context->LeScanLastEnable,
                                      Data[3] >= 0xfeu ? 0xffL
                                                       : (LONG)Data[3] + 1);
        break;
    default:
        break;
    }
}

/*
 * ..and pair its reply with it. MUST be called with InterruptLock HELD: the
 * drain owns that lock across its whole ring walk and this is called from
 * inside it.
 *
 * An unmatched reply is counted rather than dropped. A latency figure computed
 * only over the commands that happened to be easy to match would be worse than
 * no figure at all, because it would read as reassuring.
 */
static VOID
AppleBcmBtNoteHostCommandCompletedLocked(
    PAPPLE_BCM_BT_DEVICE_CONTEXT Context, USHORT Opcode, ULONGLONG NowQpc)
{
    ULONG index;

    for (index = 0; index < APPLE_BCM_BT_HOST_COMMAND_SLOTS; index++) {
        uint32_t micros;
        uint8_t bucket;

        if (Context->HostCommands[index].InUse == 0 ||
            Context->HostCommands[index].Opcode != Opcode)
            continue;

        micros = AppleBcmBtQpcDeltaMicroseconds(
            Context->HostCommands[index].SentQpc, NowQpc,
            Context->PerformanceFrequency);
        Context->HostCommands[index].InUse = 0;

        (VOID)InterlockedIncrement(&Context->HostCommandLatencySamples);
        (VOID)InterlockedExchangeAdd64(&Context->HostCommandLatencySumUs,
                                       (LONG64)micros);
        AppleBcmBtRaiseHighWater(&Context->HostCommandLatencyMaxUs, micros);
        bucket = AppleBcmBtLatencyBucket(micros);
        if (bucket < APPLE_BCM_BT_LATENCY_BUCKETS)
            (VOID)InterlockedIncrement(
                &Context->HostCommandLatencyBuckets[bucket]);
        return;
    }
    (VOID)InterlockedIncrement(&Context->HostCommandsUnmatched);
}

static VOID
AppleBcmBtDrainCompletionRings(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                               UCHAR Source)
{
    static const uint8_t ringIds[] = { 0, 1, 2, 3, 4 };
    APPLE_BCM_BT_RING_STATE *state;
    APPLE_BCM_BT_SCO_LINK_STATE scoLinkSnap;
    int scoEventPending = 0;
    size_t index;

    RtlZeroMemory(&scoLinkSnap, sizeof(scoLinkSnap));

    if (!AppleBcmBtDmaRegionReady(Context))
        return;

    switch (Source) {
    case AppleBcmBtDrainSourceDpc:
        (VOID)InterlockedIncrement(&Context->DrainFromDpc);
        break;
    case AppleBcmBtDrainSourceCommandPoll:
        (VOID)InterlockedIncrement(&Context->DrainFromCommandPoll);
        break;
    case AppleBcmBtDrainSourceReadIoctl:
        (VOID)InterlockedIncrement(&Context->DrainFromReadIoctl);
        break;
    case AppleBcmBtDrainSourceTimer:
        (VOID)InterlockedIncrement(&Context->DrainFromTimer);
        break;
    default:
        break;
    }

    state = (APPLE_BCM_BT_RING_STATE *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET);

    /*
     * THE IDLE TICK COSTS NOTHING. READ THIS BEFORE CHANGING IT.
     *
     * MEASURED 2026-08-02, and it is why 0.16.0.0's 1 ms default was wrong:
     * the loop below takes InterruptLock ONCE PER RING and
     * AppleBcmBtServiceInboundQueues takes EventLock twice more, so an
     * absolutely idle drain used to cost SEVEN WdfSpinLock acquire/release
     * pairs -- fourteen IRQL transitions to DISPATCH_LEVEL -- plus five
     * unconditional stores into the DART-mapped arena, every single time.
     *
     * On an ordinary machine that is noise. On this one the HAL is a bespoke
     * AIC extension running under m1n1's EL2 hypervisor, so an IRQL
     * transition is not necessarily a register write that stays in the guest,
     * and the arena is device-visible memory rather than ordinary cached RAM.
     * Multiplying that by a 1 ms periodic timer was a guest-wide tax paid
     * forever for work that, with no Bluetooth traffic, had nothing to do.
     *
     * So: compare all five head/tail pairs WITHOUT ANY LOCK first, and return
     * if every ring is empty. This is safe rather than merely fast. A
     * completion tail is only ever advanced by this function under
     * InterruptLock, and a head is only ever advanced by the controller's DMA;
     * so a disagreement seen here is real and is re-read authoritatively under
     * the lock below, while an agreement seen here can at worst be stale by one
     * controller write -- which the next tick, the next DPC or the next
     * IOCTL_BTHX_READ_HCI picks up. It can DELAY a frame by one poll interval.
     * It cannot drop one.
     */
    AppleBcmDartArenaReadBarrier();
    for (index = 0; index < sizeof(ringIds) / sizeof(ringIds[0]); index++) {
        const APPLE_BCM_BT_COMPLETION_RING_CONFIG *config =
            AppleBcmBtGetCompletionRingConfig(ringIds[index]);

        if (config != NULL &&
            state->CompletionTail[config->RingId] !=
                state->CompletionHead[config->RingId])
            break;
    }
    if (index == sizeof(ringIds) / sizeof(ringIds[0])) {
        /*
         * Every ring empty. Do not touch a lock, do not write the arena, do
         * not walk the pending queues -- a pended read with no frame behind it
         * is exactly the state this returns to.
         */
        (VOID)InterlockedIncrement(&Context->DrainSkippedIdle);
        return;
    }

    for (index = 0; index < sizeof(ringIds) / sizeof(ringIds[0]); index++) {
        const APPLE_BCM_BT_COMPLETION_RING_CONFIG *config =
            AppleBcmBtGetCompletionRingConfig(ringIds[index]);
        USHORT tail;

        if (config == NULL)
            continue;


        WdfSpinLockAcquire(Context->InterruptLock);
        AppleBcmDartArenaReadBarrier();
        tail = state->CompletionTail[config->RingId];
        /*
         * THE HEAD IS RE-READ EVERY ITERATION, NOT SNAPSHOTTED.
         * bcm4377_poll_completion_ring's loop condition is `while (tail !=
         * le16_to_cpu(READ_ONCE(heads[ring->ring_id])))` (hci_bcm4377.c:823),
         * so a completion the controller publishes DURING the walk is drained
         * in the same pass. A snapshot taken once above the loop parked such
         * a completion until the next drain source -- worst case one whole
         * poll tick (32 ms; MSI never delivers on this machine, so the timer
         * is the only unsolicited drain), compounding exactly during the
         * modal's bursts. The in-loop barrier below keeps the entry read
         * ordered after this head load, and KeMemoryBarrier is a compiler
         * barrier besides, so the load cannot be hoisted back into a
         * snapshot.
         */
        while (tail != state->CompletionHead[config->RingId]) {
            /*
             * THE BARRIER BELONGS BETWEEN THE HEAD LOAD AND THE ENTRY READ,
             * NOT BEFORE THE HEAD LOAD.
             *
             * bcm4377_poll_completion_ring re-reads the head with READ_ONCE
             * and issues dma_rmb() INSIDE the loop, before touching the entry
             * (hci_bcm4377.c:826-830), with the comment that the CPU must not
             * speculate through the comparison. Until 0.21.0.0 this driver's
             * only barrier here sat ABOVE the head load, which orders nothing
             * that matters: the entry-header load below has no data dependency
             * on the head, so on ARM64 it may be satisfied FIRST and return
             * the slot's pre-write contents for a completion the controller
             * has only just published.
             *
             * The consequence was a DROPPED FRAME rather than corruption --
             * the stale header fails validation, is counted malformed, and the
             * credit is still returned -- which is precisely the shape that
             * looks like a controller fault and is not one.
             */
            AppleBcmDartArenaReadBarrier();
            ULONG stride = sizeof(APPLE_BCM_BT_COMPLETION_ENTRY) +
                           config->FooterSize;
            APPLE_BCM_BT_COMPLETION_ENTRY *completion =
                (APPLE_BCM_BT_COMPLETION_ENTRY *)AppleBcmBtDmaVirtual(
                    Context, config->RingOffset + tail * stride);
            PUCHAR payload = (PUCHAR)completion + sizeof(*completion);

            switch (config->RingId) {
            case 0:
                /* Control ack: route to a waiting AppleBcmBtSendControl. */
                if (Context->ControlAckPending) {
                    if (!AppleBcmBtValidateCompletion(
                            completion, AppleBcmBtControlH2D,
                            Context->ControlGeneration,
                            APPLE_BCM_BT_CONTROL_ENTRIES, NULL))
                        Context->ControlAckFailed = TRUE;
                    Context->ControlAckPending = FALSE;
                    KeSetEvent(&Context->ControlAckEvent, IO_NO_INCREMENT,
                               FALSE);
                }
                break;

            case 2:
                /*
                 * HCI/ACL D2H event ring. Command Complete (0x0e) and Command
                 * Status (0x0f) satisfy an outstanding synchronous command;
                 * everything else is unsolicited and goes up to Windows.
                 * Event-code positions are the standard HCI event header
                 * (code, parameter length), which BTHX also assumes.
                 */
                if (AppleBcmBtEventCompletionIsPublishable(
                        AppleBcmBtHciD2H, completion->RingId,
                        completion->Length, config->FooterSize, payload)) {
                    uint16_t completedOpcode = 0;
                    BOOLEAN isReply = FALSE;
                    BOOLEAN absorbed = FALSE;

                    /*
                     * THE PAYLOAD-LOCATION FLAG IS OBSERVED, NOT OBEYED, ON
                     * THIS RING -- exactly as bcm4377_handle_event does.
                     *
                     * hci_bcm4377.c:670-671 re-points the payload at the
                     * mapped pool only when `ring->d2h_buffers_only && (flags
                     * & PAYLOAD_MAPPED)`, and d2h_buffers_only is set on
                     * acl_d2h alone (:1777). hci_d2h (:1735-1739) never sets
                     * it, so the reference ignores the flag here and reads the
                     * footer. This driver lends the event ring no pool either,
                     * so the footer is the only source that exists.
                     *
                     * Counting it costs nothing and answers a question that
                     * has never been measured on this part. Refusing on it --
                     * which 0.21.0.0 briefly did -- would have dropped a frame
                     * the reference delivers, and a dropped Command Complete
                     * is a BthMini command timeout.
                     */
                    if ((completion->Flags &
                         APPLE_BCM_BT_XFER_PAYLOAD_MAPPED) != 0)
                        (VOID)InterlockedIncrement(
                            &Context->EventPayloadMappedCount);

                    /*
                     * RECORD THE ANSWERED OPCODE HERE, ON EVERY REPLY,
                     * WHICHEVER BRANCH TAKES IT.
                     *
                     * This is the half of "which command went unanswered" that
                     * the driver can observe directly. Paired with the opcode
                     * recorded when the command was WRITTEN, a record showing
                     * written != completed with a nonzero outstanding count
                     * names the command BthMini timed out on, without needing
                     * an ETW capture or a repro.
                     */
                    isReply = AppleBcmBtHciEventCompletedOpcode(
                                  payload, completion->Length,
                                  &completedOpcode) != 0;
                    if (isReply) {
                        (VOID)InterlockedIncrement(
                            &Context->HciCommandsCompleted);
                        (VOID)InterlockedExchange(
                            &Context->HciLastCompletedOpcode,
                            (LONG)completedOpcode + 1);
                        /*
                         * TIME THE COMMANDS THE BLUETOOTH STACK ISSUED, which
                         * MaxCommandLatencyUs has never covered -- it is
                         * raised only under CommandPending, and only this
                         * driver's own bring-up commands ever set that. A
                         * reply belonging to one of ours simply finds no host
                         * slot and is counted as unmatched, which is correct:
                         * the host did not issue it.
                         */
                        AppleBcmBtNoteHostCommandCompletedLocked(
                            Context, completedOpcode,
                            (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart);
                        /*
                         * THE SCAN SUBSET'S STATUS, NOT JUST ITS ARRIVAL. A
                         * completion counter cannot tell "the chip ran the
                         * modal's scan" from "the chip refused it with
                         * Unsupported Feature / Invalid Parameters" -- both
                         * count as completed, and only the status byte
                         * separates them. Captured last-writer-wins for the
                         * four scan opcodes alone, biased +1 so a zeroed
                         * record can never impersonate a success.
                         */
                        if (AppleBcmBtClassifyLeScanOpcode(completedOpcode) !=
                            (int)AppleBcmBtLeScanOpcodeNone) {
                            uint16_t statusOpcode = 0;
                            uint8_t status = 0;

                            if (AppleBcmBtHciCommandCompleteStatus(
                                    payload, completion->Length, &statusOpcode,
                                    &status)) {
                                (VOID)InterlockedExchange(
                                    &Context->LeScanLastCompletedOpcode,
                                    (LONG)statusOpcode);
                                /* Biased +1 into a byte-wide record field:
                                 * saturate so a vendor status of 0xff cannot
                                 * alias "never seen" after the fold's
                                 * uint8_t cast. */
                                (VOID)InterlockedExchange(
                                    &Context->LeScanLastCompletionStatus,
                                    status >= 0xfeu ? 0xffL
                                                    : (LONG)status + 1);
                            }
                        }
                    }

                    /*
                     * ROUTE THE REPLY, BUT DO NOT REMOVE IT FROM THE STREAM.
                     *
                     * THE BUG THIS REPLACES. The synchronous sender used to
                     * take the reply OUT of the inbound stream here and the
                     * write path re-published it after waking -- which put it
                     * at the TAIL of an event queue that the drain had, in the
                     * meantime, been filling with everything the controller
                     * produced AFTERWARDS. BthMini therefore saw its Command
                     * Complete behind up to 32 later events, each costing its
                     * own IOCTL_BTHX_READ_HCI round trip, and saw them in an
                     * order the controller never sent. For a burst-heavy
                     * operation -- inquiry, or a connection setup -- that is
                     * seconds of head-of-line delay on the one packet the
                     * stack is timing.
                     *
                     * Now the waiter is signalled with a COPY and the frame is
                     * enqueued in stream order like every other event. The one
                     * exception is this driver's own commands (firmware chunk
                     * uploads, Reset, Read Local Version, Read BD_ADDR), whose
                     * replies must be absorbed: BthPort has no business seeing
                     * a Command Complete for a command it never issued.
                     */
                    if (isReply && Context->CommandPending &&
                        completion->Length <= APPLE_BCM_BT_MAX_EVENT_SIZE) {
                        BOOLEAN matches = AppleBcmBtHciReplyMatchesPending(
                                              completedOpcode,
                                              Context->CommandPendingOpcode) !=
                                          0;

                        if (matches) {
                            RtlCopyMemory(Context->CommandResponse, payload,
                                          completion->Length);
                            Context->CommandResponseLength = completion->Length;
                            Context->CommandPending = FALSE;
                            Context->CommandPendingOpcode = 0;
                            absorbed = Context->CommandSuppressPublish;
                            if (Context->CommandSentQpc != 0)
                                AppleBcmBtRaiseHighWater(
                                    &Context->MaxCommandLatencyUs,
                                    AppleBcmBtQpcDeltaMicroseconds(
                                        Context->CommandSentQpc,
                                        (ULONGLONG)KeQueryPerformanceCounter(
                                            NULL).QuadPart,
                                        Context->PerformanceFrequency));
                            KeSetEvent(&Context->CommandEvent, IO_NO_INCREMENT,
                                       FALSE);
                        } else {
                            /*
                             * NOT this command's reply. Before 0.16.0.0 it was
                             * consumed anyway and handed back as the answer.
                             * It is now counted, named, and -- crucially --
                             * left in the stream for the host stack that it
                             * actually belongs to.
                             */
                            (VOID)InterlockedIncrement(
                                &Context->HciReplyMismatchCount);
                            (VOID)InterlockedExchange(
                                &Context->HciLastMismatchOpcode,
                                (LONG)completedOpcode + 1);
                        }
                    }

                    AppleBcmBtTraceInboundEvent(
                        Context, completion->Length >= 1 ? payload[0] : 0,
                        Source, AppleBcmBtFrameKindEvent,
                        absorbed ? APPLE_BCM_BT_TRACE_FLAG_ABSORBED : 0u,
                        isReply ? (USHORT)(completedOpcode + 1) : (USHORT)0,
                        (USHORT)completion->Length,
                        absorbed ? 0u : (USHORT)completion->Length, 0xffffu);

                    if (!absorbed) {
                        if (completion->Length >= 2u) {
                            UCHAR evCode = payload[0];
                            if (evCode == APPLE_BCM_BT_HCI_EVT_SYNC_CONN_COMPLETE) {
                                ULONG copyLen = completion->Length < sizeof(Context->ScoLast2c)
                                                    ? completion->Length
                                                    : sizeof(Context->ScoLast2c);
                                RtlCopyMemory(Context->ScoLast2c, payload, copyLen);
                                Context->ScoLast2cLen = copyLen;
                                (VOID)InterlockedIncrement(&Context->Sco2cCount);
                            } else if (evCode == APPLE_BCM_BT_HCI_EVT_DISCONN_COMPLETE &&
                                       completion->Length >= 6u) {
                                ULONG dHandle =
                                    ((ULONG)payload[3] | ((ULONG)payload[4] << 8)) & 0x0fffu;
                                ULONG dReason = (ULONG)payload[5];
                                (VOID)InterlockedIncrement(&Context->AnyDiscCount);
                                (VOID)InterlockedExchange(&Context->AnyLastDiscHandle,
                                                          (LONG)dHandle);
                                (VOID)InterlockedExchange(&Context->AnyLastDiscReason,
                                                          (LONG)dReason);
                            } else if (evCode == 0xffu) {
                                ULONG copyLen = completion->Length < sizeof(Context->LastVendorEvt)
                                                    ? completion->Length
                                                    : sizeof(Context->LastVendorEvt);
                                RtlCopyMemory(Context->LastVendorEvt, payload, copyLen);
                                Context->LastVendorEvtLen = copyLen;
                                (VOID)InterlockedIncrement(&Context->VendorEvtCount);
                            } else if (evCode == 0x13u) {
                                ULONG copyLen = completion->Length < sizeof(Context->LastNocp)
                                                    ? completion->Length
                                                    : sizeof(Context->LastNocp);
                                RtlCopyMemory(Context->LastNocp, payload, copyLen);
                                Context->LastNocpLen = copyLen;
                                (VOID)InterlockedIncrement(&Context->NocpCount);
                            }
                        }

                        int scoEv = AppleBcmBtHciSnoopScoEvent(
                            payload, completion->Length, &Context->ScoLink);
                        if (scoEv != 0) {
                            if (scoEv > 0 && Context->ScoLink.Active) {
                                AppleBcmBtScoApplyHostConfig(
                                    &Context->ScoLink, &Context->ScoHostConfig);
                            } else if (scoEv < 0) {
                                if (completion->Length >= 6u &&
                                    payload[0] == APPLE_BCM_BT_HCI_EVT_DISCONN_COMPLETE) {
                                    ULONG dHandle =
                                        ((ULONG)payload[3] | ((ULONG)payload[4] << 8)) & 0x0fffu;
                                    ULONG dReason = (ULONG)payload[5];
                                    (VOID)InterlockedIncrement(&Context->ScoDiscCount);
                                    (VOID)InterlockedExchange(&Context->ScoLastDiscHandle,
                                                              (LONG)dHandle);
                                    (VOID)InterlockedExchange(&Context->ScoLastDiscReason,
                                                              (LONG)dReason);
                                }
                                /* Discard any pre-disconnect SCO_D2H frames
                                 * still buffered in ScoRxRing so they cannot
                                 * be processed after the link closes. */
                                Context->ScoRxTail = Context->ScoRxHead;
                            }
                            scoLinkSnap = Context->ScoLink;
                            scoEventPending = scoEv;
                        }
                        AppleBcmBtNoteEventPublished(
                            Context, payload, completion->Length,
                            (UCHAR)config->RingId, completion->Flags);
                        AppleBcmBtEnqueueInboundFrame(
                            Context, &Context->EventQueue, payload,
                            completion->Length, HciPacketEvent);
                    }
                } else if (completion->RingId == AppleBcmBtAclD2H) {
                    /*
                     * WHERE AN INBOUND ACL PAYLOAD LIVES IS DECIDED BY THE
                     * COMPLETION'S OWN FLAGS, PER FRAME -- NOT BY THE RING.
                     *
                     * Two measured defects, one branch:
                     *
                     * 2026-08-02: this branch read the completion FOOTER
                     * unconditionally, and every frame the controller had
                     * DMA'd into the mapped pool was replaced by 260 bytes of
                     * stale ring memory.
                     *
                     * 2026-08-03: the correction read the MAPPED POOL
                     * unconditionally, and a DualSense session's entire
                     * inbound ACL stream -- eight frames, the first one 20
                     * bytes (the exact size of an L2CAP Information Response,
                     * the first thing a remote answers) -- was destroyed as
                     * "malformed": MalformedCompletionCount=8 with
                     * MalformedCompletionRing=6, InboundAclDelivered=0,
                     * AclFromMappedPoolCount=0, MaxAclFrameLength=0. HID
                     * input rides on ACL, so the pad paired (SSP is pure HCI
                     * events), registered nothing, and was dropped by link
                     * supervision.
                     *
                     * The authority is bcm4377_handle_event
                     * (hci_bcm4377.c:670-683): the mapped-pool read happens
                     * ONLY when the completion carries
                     * BCM4377_XFER_RING_FLAG_PAYLOAD_MAPPED; otherwise the
                     * payload is IN THE COMPLETION FOOTER, message id and all.
                     * The controller's own H2D convention
                     * (hci_bcm4377.c:928-935) is footer-when-it-fits,
                     * mapped-when-it-does-not, and the D2H direction is
                     * symmetric: a 20-byte L2CAP response fits the event
                     * ring's 260-byte footer easily, so small ACL arrives
                     * with the flag CLEAR. Both sources are now honoured,
                     * validated identically, and recorded distinctly --
                     * AclPayloadSource says which one the LAST delivered
                     * frame used, and a malformed trace entry carries the
                     * completion's raw Flags byte in its EventCode slot so
                     * the next unplaceable completion names its own shape.
                     */
                    const APPLE_BCM_BT_TRANSFER_RING_CONFIG *aclConfig =
                        AppleBcmBtGetTransferRingConfig(AppleBcmBtAclD2H);
                    UCHAR slot = 0;
                    PUCHAR aclData = NULL;
                    ULONG aclLength = completion->Length;
                    USHORT traceSlot = 0xffffu;
                    BOOLEAN truncated = FALSE;
                    BOOLEAN fromPool = FALSE;

                    if ((completion->Flags &
                         APPLE_BCM_BT_XFER_PAYLOAD_MAPPED) != 0) {
                        PUCHAR pool = AppleBcmBtAclPoolVirtual(Context, FALSE);

                        if (aclConfig != NULL && pool != NULL &&
                            aclConfig->MappedPayloadSize != 0 &&
                            AppleBcmBtDecodeMessageId(completion->MessageId,
                                                      Context->AclGeneration,
                                                      aclConfig->EntryCount,
                                                      &slot)) {
                            aclData = pool +
                                      (ULONG)slot * aclConfig->MappedPayloadSize;
                            traceSlot = slot;
                            fromPool = TRUE;
                            if (aclLength > aclConfig->MappedPayloadSize) {
                                /* The controller cannot legitimately report
                                 * more than it was lent. Clamp, count, and
                                 * SAY SO -- silently trusting it would read
                                 * past the pool. */
                                aclLength = aclConfig->MappedPayloadSize;
                                truncated = TRUE;
                                (VOID)InterlockedIncrement(
                                    &Context->TruncatedFrameCount);
                            }
                        }
                    } else {
                        /*
                         * FOOTER-DELIVERED. The payload bytes follow the
                         * completion entry itself, bounded by THIS completion
                         * ring's footer size -- the same bound the event
                         * branch enforces. The message id is not a pool slot
                         * here and is deliberately not decoded, exactly as
                         * bcm4377_handle_event extracts it only on the mapped
                         * path.
                         */
                        if (aclLength <= config->FooterSize)
                            aclData = payload;
                    }

                    if (aclData == NULL) {
                        /*
                         * A completion this driver cannot place. Fail closed:
                         * deliver NOTHING rather than deliver the wrong
                         * buffer. The credit is still returned below. The
                         * EventCode byte of this trace entry is the
                         * completion's raw Flags -- the one datum the
                         * 2026-08-03 diagnosis had to reconstruct from the
                         * reference driver instead of reading off the record.
                         */
                        AppleBcmBtNoteMalformedCompletion(
                            Context, completion->RingId,
                            (USHORT)completion->Length);
                        AppleBcmBtTraceInboundEvent(
                            Context, completion->Flags, Source,
                            AppleBcmBtFrameKindMalformed,
                            APPLE_BCM_BT_TRACE_FLAG_DROPPED, 0,
                            (USHORT)completion->Length, 0, traceSlot);
                    } else {
                        AppleBcmDartArenaReadBarrier();
                        if (!AppleBcmBtValidateHciAclFrame(aclData,
                                                           aclLength)) {
                            AppleBcmBtNoteMalformedCompletion(
                                Context, completion->RingId,
                                (USHORT)completion->Length);
                            AppleBcmBtTraceInboundEvent(
                                Context, completion->Flags, Source,
                                AppleBcmBtFrameKindMalformed,
                                APPLE_BCM_BT_TRACE_FLAG_DROPPED, 0,
                                (USHORT)completion->Length, 0, traceSlot);
                        } else {
                            if (fromPool)
                                (VOID)InterlockedIncrement(
                                    &Context->AclFromMappedPoolCount);
                            (VOID)InterlockedExchange(
                                &Context->AclPayloadSourceLast,
                                fromPool ? 1 : 2);
                            AppleBcmBtRaiseHighWater(
                                &Context->MaxAclFrameLength, aclLength);
                            AppleBcmBtTraceInboundEvent(
                                Context, aclData[0], Source,
                                AppleBcmBtFrameKindAcl,
                                (UCHAR)((fromPool
                                             ? APPLE_BCM_BT_TRACE_FLAG_FROM_POOL
                                             : 0u) |
                                        (truncated
                                             ? APPLE_BCM_BT_TRACE_FLAG_TRUNCATED
                                             : 0u)),
                                0, (USHORT)completion->Length,
                                (USHORT)aclLength, traceSlot);
                            AppleBcmBtEnqueueInboundFrame(
                                Context, &Context->AclRxQueue, aclData,
                                aclLength, HciPacketAclData);
                        }
                    }
                } else {
                    /*
                     * NEITHER SHAPE. Previously this fell out of the if/else
                     * with no counter, no log and no record -- the frame
                     * simply ceased to exist. An oversized HCI event and a
                     * completion naming a transfer ring that does not report
                     * here both land here.
                     */
                    AppleBcmBtNoteMalformedCompletion(
                        Context, completion->RingId,
                        (USHORT)completion->Length);
                    AppleBcmBtTraceInboundEvent(
                        Context, 0, Source, AppleBcmBtFrameKindMalformed,
                        APPLE_BCM_BT_TRACE_FLAG_DROPPED, 0,
                        (USHORT)completion->Length, 0, 0xffffu);
                }
                (VOID)InterlockedExchange(&Context->RuntimeDirty, 1);
                /* Unconditional, exactly as hci_bcm4377.c:694-700 does it: a
                 * frame this driver dropped still consumed a lent buffer, and
                 * not giving it back would starve the ring just as surely. */
                AppleBcmBtCreditD2hRing(Context, state, completion->RingId);
                break;

            case 4:
                /*
                 * SCO D2H event ring (HCI_SCODATA_PKT). Route valid frames into
                 * the bounded ScoRxRing for AppleBcmBtHfpAcxOnScoRx() outside
                 * InterruptLock; return D2H ring credit unconditionally.
                 */
                (VOID)InterlockedIncrement(&Context->ScoInboundFrames);
                if (Context->HfpState != NULL &&
                    completion->RingId == AppleBcmBtScoD2H &&
                    (completion->Flags & APPLE_BCM_BT_XFER_PAYLOAD_MAPPED) == 0 &&
                    completion->Length >= APPLE_BCM_BT_SCO_HDR_SIZE &&
                    completion->Length <= config->FooterSize &&
                    completion->Length <= APPLE_BCM_BT_SCO_FOOTER_SIZE) {
                    ULONG nextHead =
                        (Context->ScoRxHead + 1u) &
                        (APPLE_BCM_BT_SCO_RX_RING_DEPTH - 1u);
                    if (nextHead != Context->ScoRxTail) {
                        APPLE_BCM_BT_SCO_RX_FRAME *slot =
                            &Context->ScoRxRing[Context->ScoRxHead];
                        ULONG sampleLen = completion->Length < sizeof(Context->ScoLastRxSample)
                                              ? completion->Length
                                              : sizeof(Context->ScoLastRxSample);
                        slot->Length = (uint16_t)completion->Length;
                        RtlCopyMemory(slot->Data, payload, completion->Length);
                        RtlCopyMemory(Context->ScoLastRxSample, payload, sampleLen);
                        Context->ScoLastRxSampleLen = sampleLen;
                        (VOID)InterlockedExchange(&Context->ScoLastRxLen,
                                                  (LONG)completion->Length);
                        Context->ScoRxHead = nextHead;
                    } else {
                        (VOID)InterlockedIncrement(&Context->ScoInboundDropped);
                    }
                } else {
                    (VOID)InterlockedIncrement(&Context->ScoInboundDropped);
                }
                (VOID)InterlockedExchange(&Context->RuntimeDirty, 1);
                AppleBcmBtCreditD2hRing(Context, state, completion->RingId);
                break;

            case 1:
            case 3:
            default:
                /* HCI and SCO transfer-ack rings. Nothing waits on these (the
                 * HCI command path is satisfied by its event on ring 2), so
                 * advancing the tail returns the slot to firmware. Matches
                 * hci_bcm4377.c's unconditional drain of every ack ring. */
                break;
            }
            tail = (USHORT)((tail + 1) % config->EntryCount);
        }
        /* Only when it MOVED. This is a store into device-visible arena
         * memory; issuing it on a ring that had nothing in it is five wasted
         * uncached writes per pass and was part of what made a 1 ms tick
         * expensive. */
        if (state->CompletionTail[config->RingId] != tail) {
            state->CompletionTail[config->RingId] = tail;
            AppleBcmDartArenaWriteBarrier();
        }
        WdfSpinLockRelease(Context->InterruptLock);
    }

    /*
     * Hand the frames to their readers OUTSIDE InterruptLock.
     *
     * The ring walk above only enqueues. Completing a request runs BthMini's
     * completion routine synchronously, and doing that under one of this
     * driver's spinlocks is a deadlock against any lock BthMini takes there --
     * as well as an unbounded hold on the lock the ISR path needs. Servicing
     * once here, after every ring has been drained, also batches a burst
     * instead of completing one request per completion entry.
     */
    AppleBcmBtServiceInboundQueues(Context);

    if (scoEventPending != 0 && Context->HfpState != NULL) {
        AppleBcmBtHfpAcxOnScoLinkEvent(Context, &scoLinkSnap, scoEventPending);
    }

    /* Dispatch queued inbound SCO audio packets OUTSIDE InterruptLock. */
    if (Context->HfpState != NULL) {
        for (;;) {
            APPLE_BCM_BT_SCO_RX_FRAME frame;
            BOOLEAN haveSco = FALSE;

            WdfSpinLockAcquire(Context->InterruptLock);
            if (Context->ScoRxTail != Context->ScoRxHead) {
                frame = Context->ScoRxRing[Context->ScoRxTail];
                Context->ScoRxTail =
                    (Context->ScoRxTail + 1u) &
                    (APPLE_BCM_BT_SCO_RX_RING_DEPTH - 1u);
                haveSco = TRUE;
            }
            WdfSpinLockRelease(Context->InterruptLock);

            if (!haveSco)
                break;
            AppleBcmBtHfpAcxOnScoRx(Context, frame.Data, frame.Length);
        }
    }
}

BOOLEAN
AppleBcmBtEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context =
        AppleBcmBtGetContext(WdfInterruptGetDevice(Interrupt));

    UNREFERENCED_PARAMETER(MessageId);

    /*
     * A message-signaled interrupt is exclusively ours, so this message is
     * unambiguously identified as belonging to this function without reading
     * any device register -- and it is already acknowledged by delivery
     * (hci_bcm4377.c:2356 "MSIs are acked automatically instead"). Claiming it
     * is therefore correct; there is nothing to test and nothing to write.
     *
     * InterruptCount is the evidence that MSI delivery actually works on this
     * platform, which is currently an open question. Bring-up logs it, and
     * AppleBcmBtWaitRouted's fallback path reports when it stayed zero.
     */
    InterlockedIncrement(&context->InterruptCount);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID
AppleBcmBtEvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context = AppleBcmBtGetContext(AssociatedObject);
    ULONG bootstage = 0;
    ULONG rtiStatus = 0;

    UNREFERENCED_PARAMETER(Interrupt);

    /* bcm4377_irq() reads both of these on every message and signals its
     * boot-progress completion when either changes (hci_bcm4377.c:843-855).
     * The DPC runs on every message, including messages that arrive while the
     * BARs are being torn down, so the planner's NULL/length refusal is the
     * thing that keeps this path safe rather than the old bare
     * `context->Bar2 == NULL` test that only covered one of the two ways this
     * could go wrong. */
    if (!AppleBcmBtBar2Read32(context, APPLE_BCM_BT_BAR2_BOOTSTAGE,
                              &bootstage) ||
        !AppleBcmBtBar2Read32(context, APPLE_BCM_BT_BAR2_RTI_STATUS,
                              &rtiStatus))
        return;
    if (bootstage != context->LastBootstage ||
        rtiStatus != context->LastRtiStatus) {
        BT_LOG(DPFLTR_INFO_LEVEL, "bootstage %lu->%lu rti %lu->%lu\n",
              context->LastBootstage, bootstage, context->LastRtiStatus,
              rtiStatus);
        context->LastBootstage = bootstage;
        context->LastRtiStatus = rtiStatus;
        KeSetEvent(&context->BootEvent, IO_NO_INCREMENT, FALSE);
    } else if (!context->TransportReady) {
        InterlockedIncrement(&context->SpuriousInterruptCount);
    }

    /* hci_bcm4377.c:857-858: an RTI status above 2 is an error state the
     * driver reports but does not act on. */
    if (rtiStatus > APPLE_BCM_BT_RTI_STATE_TWO) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "controller reports RTI status %lu (>2), which the reference "
              "implementation treats as an error state\n",
              rtiStatus);
    }

    AppleBcmBtDrainCompletionRings(context, AppleBcmBtDrainSourceDpc);
}

/*
 * THE PERIODIC COMPLETION-RING POLL, and the only reason an unsolicited event
 * has a bounded delivery latency on a platform where MSI may not deliver.
 *
 * WHAT THIS FIXES, MEASURED 2026-08-02. Pairing with a phone worked -- the
 * device appeared, sat on "Connecting" for seconds, and then completed -- and
 * separately the Settings "Add device" modal opened, listed devices, and then
 * abandoned itself. Both are the same defect. Before this timer existed the
 * completion rings had two drain sites and BOTH required the host to be
 * mid-command: the MSI DPC, and the 10 ms poll slice inside
 * AppleBcmBtWaitRouted, which only runs while a synchronous command is
 * outstanding. So an event the host was WAITING FOR but had not asked a
 * question to get -- Connection Complete, Inquiry Complete, IO Capability
 * Request, Link Key Request -- sat in the controller's ring until the stack's
 * own retry timer fired the next command and the poll incidentally found it.
 * That is "works, but takes seconds, and sometimes the caller gives up first",
 * exactly.
 *
 * The drain is cheap when idle: five head/tail comparisons in host memory
 * under a spinlock, and no MMIO at all unless something is actually there.
 */
static VOID
AppleBcmBtEvtPollTimer(WDFTIMER Timer)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context =
        AppleBcmBtGetContext(WdfTimerGetParentObject(Timer));

    if (!context->TransportReady ||
        InterlockedCompareExchange(&context->PollStopping, 0, 0) != 0 ||
        AppleBcmBtPollPaused(context))
        return;
    (VOID)InterlockedIncrement(&context->PollTicks);
    AppleBcmBtDrainCompletionRings(context, AppleBcmBtDrainSourceTimer);

    if (!context->PollTimerBackedOff && context->PollIdleIntervalMs != 0 &&
        InterlockedCompareExchange(&context->InterruptCount, 0, 0) > 0) {
        context->PollTimerBackedOff = TRUE;
        BT_LOG(DPFLTR_INFO_LEVEL,
              "MSI delivery confirmed (%ld messages); the completion-ring poll "
              "backs off from %lu ms to %lu ms. The DPC is doing the work and "
              "the timer is now only a missed-interrupt safety net\n",
              context->InterruptCount, context->PollIntervalMs,
              context->PollIdleIntervalMs);
    }

    /* Re-arm one-shot timer at the active or backed-off idle interval so
     * demotion actually changes the firing cadence (KMDF periodic timers keep
     * their creation-time period regardless of WdfTimerStart's DueTime). */
    if (context->TransportReady &&
        InterlockedCompareExchange(&context->PollStopping, 0, 0) == 0 &&
        !AppleBcmBtPollPaused(context)) {
        ULONG interval = (context->PollTimerBackedOff &&
                          context->PollIdleIntervalMs != 0)
                             ? context->PollIdleIntervalMs
                             : context->PollIntervalMs;
        if (interval != 0)
            (VOID)WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(interval));
    }

    /*
     * ..and re-publish the record, on a throttled cadence, so the NEXT hand
     * test produces evidence instead of the byte-identical blob the
     * 2026-08-02 session produced. Persisting needs PASSIVE_LEVEL (it opens a
     * registry key), so it is handed to a work item; this callback runs at
     * DISPATCH.
     */
    if (context->TelemetryPersistIntervalMs == 0 ||
        context->PersistWorkItem == NULL)
        return;
    /*
     * THE DIRTY GATE IS BYPASSED WHEN THE INTERVAL WAS EXPLICITLY CONFIGURED
     * (0.24.0.0). The gate exists so an idle radio costs zero registry
     * writes, and by default it still does -- but it is also why the
     * 0.22.0.0 modal captures were undecidable: with nothing marking the
     * record dirty, PollTicks froze across captures and "no new driver
     * activity after the click" could not be told apart from "the record was
     * never rewritten after the click". An operator who set
     * TelemetryPersistIntervalMs asked for a cadence; honouring it
     * unconditionally makes every capture self-provingly fresh
     * (RuntimePersistCount and PollTicks advance between any two reads).
     */
    if (!context->TelemetryPersistExplicit &&
        InterlockedCompareExchange(&context->RuntimeDirty, 0, 0) == 0)
        return;
    {
        ULONGLONG now = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
        uint32_t sinceUs = AppleBcmBtQpcDeltaMicroseconds(
            context->LastPersistQpc, now, context->PerformanceFrequency);

        if (context->LastPersistQpc != 0 &&
            sinceUs < context->TelemetryPersistIntervalMs * 1000u)
            return;
        context->LastPersistQpc = now;
    }
    WdfWorkItemEnqueue(context->PersistWorkItem);
}

static VOID
AppleBcmBtEvtPersistWorkItem(WDFWORKITEM WorkItem)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context =
        AppleBcmBtGetContext(WdfWorkItemGetParentObject(WorkItem));

    (VOID)InterlockedExchange(&context->RuntimeDirty, 0);
    AppleBcmBtPersistTelemetry(context);
}

/* ------------------------------------------------------------------ *
 * Physical firmware boot and RTI handshake
 *
 * Ported from hci_bcm4377.c bcm4377_boot() (:1827-1905) and
 * bcm4377_setup_rti() (:1907-1963). Every register offset used here is
 * defined in AppleBcmBluetooth.h with its own hci_bcm4377.c line citation.
 * ------------------------------------------------------------------ */

/*
 * Wait for BOOTSTAGE or RTI_STATUS to reach TargetValue.
 *
 * The reference driver waits on a completion its ISR signals. This does the
 * same via BootEvent, but ALSO re-reads the register on every expired slice,
 * because MSI delivery is not yet established on J414s and a bring-up that can
 * only make progress via interrupts would be untestable here. The register is
 * the ground truth in both cases -- the interrupt only ever tells us when to
 * look -- so polling it cannot produce a false positive.
 *
 * Records that the fallback was used, and never reports success without the
 * register actually holding TargetValue.
 */
static NTSTATUS
AppleBcmBtWaitBootProgress(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                           ULONG RegisterOffset, ULONG TargetValue,
                           ULONG TimeoutMilliseconds, PCSTR Stage)
{
    const ULONG sliceMs = 10;
    LARGE_INTEGER timeout;
    ULONG elapsed;
    ULONG observed = 0;

    timeout.QuadPart = -((LONGLONG)sliceMs * 10 * 1000);
    for (elapsed = 0; elapsed < TimeoutMilliseconds; elapsed += sliceMs) {
        NTSTATUS waitStatus;

        if (!AppleBcmBtBar2Read32(Context, RegisterOffset, &observed))
            return AppleBcmBtBarRefusalStatus();
        if (observed == TargetValue)
            return STATUS_SUCCESS;

        waitStatus = KeWaitForSingleObject(&Context->BootEvent, Executive,
                                           KernelMode, FALSE, &timeout);
        KeClearEvent(&Context->BootEvent);
        if (waitStatus == STATUS_TIMEOUT && Context->Interrupt != NULL &&
            !Context->PolledFallbackUsed) {
            Context->PolledFallbackUsed = TRUE;
            BT_LOG(DPFLTR_WARNING_LEVEL,
                  "stage=%hs no MSI delivery within %lu ms; falling back to "
                  "BOUNDED REGISTER POLLING for boot progress. This is a "
                  "fallback, NOT interrupt-driven operation\n",
                  Stage, sliceMs);
        }
    }

    if (!AppleBcmBtBar2Read32(Context, RegisterOffset, &observed))
        return AppleBcmBtBarRefusalStatus();
    if (observed == TargetValue)
        return STATUS_SUCCESS;

    BT_LOG(DPFLTR_ERROR_LEVEL,
          "stage=%hs timed out after %lu ms: BAR2+0x%lx reads %lu, expected "
          "%lu (interrupts seen: %ld). Failing closed -- firmware is NOT "
          "running\n",
          Stage, TimeoutMilliseconds, Context->Bar2Offset + RegisterOffset,
          observed, TargetValue, Context->InterruptCount);
    return STATUS_IO_TIMEOUT;
}

/*
 * Reads one manifest-referenced blob and returns it to the caller, having
 * re-verified its SHA-256 pin. AppleBcmBtVerifyManifestEntry above verifies and
 * then frees; the firmware image has to be verified AND kept, and re-hashing
 * the bytes we are actually about to DMA (rather than trusting an earlier pass
 * over a separate read) is the point.
 */
static NTSTATUS
AppleBcmBtReadVerifiedBlob(PCUNICODE_STRING DirectoryPath,
                           const APPLE_BCM_BT_MANIFEST_ENTRY *Entry,
                           const char *RoleName, ULONG MaxLength,
                           PVOID *Buffer, PULONG Length)
{
    WCHAR pathBuffer[APPLE_BCM_BT_MANIFEST_PATH_MAX + 32];
    UNICODE_STRING fullPath;
    PVOID data = NULL;
    ULONG length = 0;
    NTSTATUS status;

    *Buffer = NULL;
    *Length = 0;

    RtlZeroMemory(pathBuffer, sizeof(pathBuffer));
    fullPath.Buffer = pathBuffer;
    fullPath.MaximumLength = sizeof(pathBuffer);
    fullPath.Length = 0;
    status = AppleBcmBtBuildBlobPath(DirectoryPath, Entry, &fullPath);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleBcmBtReadFileFully(&fullPath, &data, &length);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "role '%hs' open/read failed: 0x%x (%wZ)\n", RoleName, status,
              &fullPath);
        return status;
    }
    if (length == 0 || length > MaxLength) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "role '%hs' is %lu bytes, outside the accepted range "
              "(1..%lu); refusing to stage it\n",
              RoleName, length, MaxLength);
        ExFreePoolWithTag(data, APPLE_BCM_BT_POOL_TAG);
        return STATUS_FILE_TOO_LARGE;
    }
    if (!AppleBcmBtVerifyBlobSha256((const uint8_t *)data, length,
                                    Entry->Sha256Hex)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "role '%hs' SHA-256 mismatch on the bytes about to be staged; "
              "refusing\n", RoleName);
        ExFreePoolWithTag(data, APPLE_BCM_BT_POOL_TAG);
        return STATUS_IMAGE_CHECKSUM_MISMATCH;
    }
    *Buffer = data;
    *Length = length;
    return STATUS_SUCCESS;
}

/*
 * Acquire the DART client, size and map the single arena, and lay out every
 * device-visible region inside it.
 *
 * Arena order and the reason it is sized from the real firmware length are in
 * AppleBcmBluetoothDart.h. The worst-case fit inside Bluetooth's usable
 * partition is asserted at build time below.
 */
_Static_assert(APPLE_BCM_BT_FIRMWARE_MAX_SIZE + APPLE_BCM_BT_DMA_SIZE +
                       2u * APPLE_BCM_BT_ACL_POOL_ALIGNED <=
                   0x7f8000u,
               "worst-case Bluetooth arena must fit the usable 8 MiB DART "
               "partition (510 of 512 pages after the provider's guard pages)");

static NTSTATUS
AppleBcmBtSetupDartArena(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                         ULONG FirmwareLength)
{
    ULONG firmwareAligned = APPLE_BCM_BT_DART_ALIGN_UP(FirmwareLength);
    ULONG arenaLength;
    PVOID virtual;
    uint64_t iova;
    NTSTATUS status;

    arenaLength = APPLE_BCM_BT_DMA_SIZE + 2u * APPLE_BCM_BT_ACL_POOL_ALIGNED +
                  firmwareAligned;

    status = AppleBcmDartArenaCreate(&Context->DartClient, &Context->Arena,
                                     arenaLength, "AppleBcmBluetooth");
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=dart-arena status=0x%x could not map a %lu-byte arena\n",
              status, arenaLength);
        return status;
    }

    /* Converged-IPC context + ring state + all rings. Granule-aligned so every
     * internal offset keeps its natural alignment. */
    if (!AppleBcmDartArenaAlloc(&Context->Arena, APPLE_BCM_BT_DMA_SIZE,
                                APPLE_BCM_BT_DART_GRANULE, &virtual, &iova))
        goto FailLayout;
    Context->ContextVirtual = (PUCHAR)virtual;
    Context->ContextIova = iova;

    if (!AppleBcmDartArenaAlloc(&Context->Arena,
                                APPLE_BCM_BT_ACL_PAYLOAD_POOL_SIZE,
                                APPLE_BCM_BT_DART_GRANULE, &virtual, &iova))
        goto FailLayout;
    Context->AclH2dVirtual = (PUCHAR)virtual;
    Context->AclH2dIova = iova;

    if (!AppleBcmDartArenaAlloc(&Context->Arena,
                                APPLE_BCM_BT_ACL_PAYLOAD_POOL_SIZE,
                                APPLE_BCM_BT_DART_GRANULE, &virtual, &iova))
        goto FailLayout;
    Context->AclD2hVirtual = (PUCHAR)virtual;
    Context->AclD2hIova = iova;

    if (!AppleBcmDartArenaAlloc(&Context->Arena, firmwareAligned,
                                APPLE_BCM_BT_DART_GRANULE, &virtual, &iova))
        goto FailLayout;
    Context->FirmwareVirtual = (PUCHAR)virtual;
    Context->FirmwareIova = iova;

    Context->ArenaReady = TRUE;
    /* The controller has not been given this IOVA yet. */
    Context->DartReleaseSafe = TRUE;
    BT_LOG(DPFLTR_INFO_LEVEL,
          "stage=dart-arena arena iova=0x%llx len=0x%lx; ctx=0x%llx "
          "acl-h2d=0x%llx acl-d2h=0x%llx fw=0x%llx\n",
          (unsigned long long)Context->Arena.Iova, arenaLength,
          (unsigned long long)Context->ContextIova,
          (unsigned long long)Context->AclH2dIova,
          (unsigned long long)Context->AclD2hIova,
          (unsigned long long)Context->FirmwareIova);
    return STATUS_SUCCESS;

FailLayout:
    BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
          "stage=dart-arena sub-allocation failed; the arena is too small for "
          "the required layout\n");
    AppleBcmDartArenaDestroy(&Context->DartClient, &Context->Arena,
                             "AppleBcmBluetooth");
    Context->ArenaReady = FALSE;
    return STATUS_INSUFFICIENT_RESOURCES;
}

/*
 * bcm4377_boot(): stage the firmware image in DART-visible memory, point the
 * controller at its IOVA, ring the firmware doorbell, and require bootstage 2.
 */
static NTSTATUS
AppleBcmBtBootFirmware(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                       const VOID *Firmware, ULONG FirmwareLength)
{
    ULONG bootstage = 0;
    ULONG rtiStatus = 0;
    NTSTATUS status;

    /* hci_bcm4377.c:1835-1848 -- both must read 0 before a boot attempt, and a
     * nonzero value is a hard error rather than something to reset through.
     *
     * THESE ARE THE FIRST TWO BAR2 ACCESSES OF THE WHOLE DRIVER. Everything
     * before this point touched only BAR0 (the OTP window) and configuration
     * space, so if the BAR2 geometry is wrong -- a variant whose registers are
     * 4 MiB lower, an aperture smaller than the two-part sum -- this is where
     * it would have frozen the machine. It is now planned first. */
    if (!AppleBcmBtBar2Read32(Context, APPLE_BCM_BT_BAR2_BOOTSTAGE,
                              &bootstage) ||
        !AppleBcmBtBar2Read32(Context, APPLE_BCM_BT_BAR2_RTI_STATUS,
                              &rtiStatus))
        return AppleBcmBtBarRefusalStatus();
    if (bootstage != 0 || rtiStatus != 0) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=firmware-boot refusing to boot: bootstage=%lu "
              "rti_status=%lu, both must be 0. The controller is already part "
              "way through a boot (stale state from a previous owner?)\n",
              bootstage, rtiStatus);
        return STATUS_DEVICE_NOT_READY;
    }

    RtlCopyMemory(Context->FirmwareVirtual, Firmware, FirmwareLength);
    Context->FirmwareLength = FirmwareLength;
    AppleBcmDartArenaWriteBarrier();

    /*
     * Open the controller's host-DMA window (hci_bcm4377.c:1864-1868). LO/HI
     * are 0 and SIZE is the device's own DMA mask: this is the controller-side
     * address filter, entirely separate from the DART. Our IOVAs sit inside
     * this range by construction (the whole client window is at 0x20000000,
     * far below 0xfffffe00).
     */
    Context->DartReleaseSafe = FALSE;
    if (!AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_LO, 0) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_HI, 0) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_SIZE,
                               APPLE_BCM_BT_DEVICE_DMA_MASK))
        return AppleBcmBtBarRefusalStatus();
    if (Context->StartPath != AppleBcmBtStartPathCold)
        AppleBcmBtTelemetrySetWarmRecovery(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtWarmRecoveryHostWindowProgrammed);

    /* hci_bcm4377.c:1870-1876: firmware IOVA + size, then the doorbell. */
    if (!AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_FW_LO,
                               (ULONG)(Context->FirmwareIova & 0xffffffffull)) ||
        !AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_FW_HI,
                               (ULONG)(Context->FirmwareIova >> 32)) ||
        !AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_FW_SIZE,
                               FirmwareLength))
        return AppleBcmBtBarRefusalStatus();
    KeClearEvent(&Context->BootEvent);
    if (!AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_FW_DOORBELL, 0))
        return AppleBcmBtBarRefusalStatus();

    BT_LOG(DPFLTR_INFO_LEVEL,
          "stage=firmware-boot %lu bytes staged at iova=0x%llx; doorbell "
          "rung, waiting up to %u ms for bootstage %u\n",
          FirmwareLength, (unsigned long long)Context->FirmwareIova,
          APPLE_BCM_BT_BOOT_TIMEOUT_MS, APPLE_BCM_BT_BOOTSTAGE_BOOTED);

    status = AppleBcmBtWaitBootProgress(Context, APPLE_BCM_BT_BAR2_BOOTSTAGE,
                                        APPLE_BCM_BT_BOOTSTAGE_BOOTED,
                                        APPLE_BCM_BT_BOOT_TIMEOUT_MS,
                                        "firmware-boot");
    if (!NT_SUCCESS(status))
        return status;

    BT_LOG(DPFLTR_INFO_LEVEL, "%s",
          "stage=firmware-booted controller reached bootstage 2\n");
    return STATUS_SUCCESS;
}

/*
 * A driver replacement creates a new WDF device object, so it cannot retain
 * the previous object's DART arena. The old object revokes the controller's
 * host-DMA window before its cleanup releases that arena; with DMA fenced, a
 * new object can stop RTI and publish a fresh arena without resetting the PCI
 * function (FLR is fatal to both functions of this combo die).
 */
static NTSTATUS
AppleBcmBtStopWarmRti(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    NTSTATUS status;

    if (!Context->WarmFirmwareRebind)
        return STATUS_INVALID_DEVICE_STATE;
    if (!AppleBcmBtBar0Write32(Context,
                               APPLE_BCM_BT_BAR0_HOST_WINDOW_SIZE, 0) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_LO, 0) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_HI, 0))
        return AppleBcmBtBarRefusalStatus();
    Context->DartReleaseSafe = TRUE;

    KeClearEvent(&Context->BootEvent);
    if (!AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_RTI_CONTROL, 0))
        return AppleBcmBtBarRefusalStatus();
    status = AppleBcmBtWaitBootProgress(
        Context, APPLE_BCM_BT_BAR2_RTI_STATUS, 0,
        APPLE_BCM_BT_TIMEOUT_MS, "warm-rebind-rti-stop");
    AppleBcmBtTelemetrySetTeardownRtiStatus(
        &Context->Telemetry, NT_SUCCESS(status) ? 0u : Context->LastRtiStatus);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
               "stage=warm-rebind RTI did not stop (status=0x%x, rti=%lu); "
               "host DMA remains revoked and the start is refused\n",
               status, Context->LastRtiStatus);
        return status;
    }
    AppleBcmBtTelemetrySetWarmRecovery(
        &Context->Telemetry,
        (uint8_t)AppleBcmBtWarmRecoveryRtiStopped);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmBtOpenFreshHostWindow(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    Context->DartReleaseSafe = FALSE;
    if (!AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_LO, 0) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_HI, 0) ||
        !AppleBcmBtBar0Write32(Context,
                               APPLE_BCM_BT_BAR0_HOST_WINDOW_SIZE,
                               APPLE_BCM_BT_DEVICE_DMA_MASK))
        return AppleBcmBtBarRefusalStatus();
    return STATUS_SUCCESS;
}

/*
 * bcm4377_setup_rti(): drive RTI 0 -> 1, reopen the RTI IOVA window, publish
 * the converged-IPC context, then drive RTI 1 -> 2.
 */
static NTSTATUS
AppleBcmBtSetupRti(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    APPLE_BCM_BT_CONTEXT_ADDRESSES addresses;
    APPLE_BCM_BT_CONTEXT *ipcContext;
    NTSTATUS status;

    /* hci_bcm4377.c:1911-1929 */
    KeClearEvent(&Context->BootEvent);
    if (!AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_RTI_CONTROL,
                               APPLE_BCM_BT_RTI_STATE_ONE))
        return AppleBcmBtBarRefusalStatus();
    status = AppleBcmBtWaitBootProgress(Context, APPLE_BCM_BT_BAR2_RTI_STATUS,
                                        APPLE_BCM_BT_RTI_STATE_ONE,
                                        APPLE_BCM_BT_TIMEOUT_MS, "rti-state-1");
    if (!NT_SUCCESS(status))
        return status;
    AppleBcmBtTelemetrySetRtiState(&Context->Telemetry,
                                   APPLE_BCM_BT_RTI_STATE_ONE);

    /* hci_bcm4377.c:1931-1935 "allow access to the entire IOVA space again" --
     * again a controller-side filter, not a DART operation. */
    if (!AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_RTI_WINDOW_LO, 0) ||
        !AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_RTI_WINDOW_HI, 0) ||
        !AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_RTI_WINDOW_SIZE,
                               APPLE_BCM_BT_DEVICE_DMA_MASK))
        return AppleBcmBtBarRefusalStatus();

    /* Build the converged-IPC context in arena memory, with every address an
     * IOVA. Identical construction to the synthetic path -- the accessors do
     * the transport-specific part. */
    RtlZeroMemory(Context->ContextVirtual, APPLE_BCM_BT_DMA_SIZE);
    addresses.PeripheralInfo =
        AppleBcmBtDmaLogical(Context, APPLE_BCM_BT_PERIPHERAL_OFFSET);
    addresses.CompletionHeads = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET +
                     FIELD_OFFSET(APPLE_BCM_BT_RING_STATE, CompletionHead));
    addresses.TransferTails = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET +
                     FIELD_OFFSET(APPLE_BCM_BT_RING_STATE, TransferTail));
    addresses.CompletionTails = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET +
                     FIELD_OFFSET(APPLE_BCM_BT_RING_STATE, CompletionTail));
    addresses.TransferHeads = AppleBcmBtDmaLogical(
        Context, APPLE_BCM_BT_RING_STATE_OFFSET +
                     FIELD_OFFSET(APPLE_BCM_BT_RING_STATE, TransferHead));
    addresses.ControlCompletionRing =
        AppleBcmBtDmaLogical(Context, APPLE_BCM_BT_CONTROL_ACK_OFFSET);
    addresses.ControlTransferRing =
        AppleBcmBtDmaLogical(Context, APPLE_BCM_BT_CONTROL_XFER_OFFSET);
    addresses.Scratch = 0;
    ipcContext = (APPLE_BCM_BT_CONTEXT *)AppleBcmBtDmaVirtual(
        Context, APPLE_BCM_BT_CONTEXT_OFFSET);
    AppleBcmBtBuildContext(ipcContext, &addresses,
                           APPLE_BCM_BT_CONTROL_ENTRIES,
                           APPLE_BCM_BT_CONTROL_ACK_ENTRIES, 0);
    AppleBcmDartArenaWriteBarrier();

    /* hci_bcm4377.c:1937-1942 */
    if (!AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_CONTEXT_LO,
                               (ULONG)(Context->ContextIova & 0xffffffffull)) ||
        !AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_CONTEXT_HI,
                               (ULONG)(Context->ContextIova >> 32)))
        return AppleBcmBtBarRefusalStatus();
    KeClearEvent(&Context->BootEvent);
    if (!AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_RTI_CONTROL,
                               APPLE_BCM_BT_RTI_STATE_TWO))
        return AppleBcmBtBarRefusalStatus();
    status = AppleBcmBtWaitBootProgress(Context, APPLE_BCM_BT_BAR2_RTI_STATUS,
                                        APPLE_BCM_BT_RTI_STATE_TWO,
                                        APPLE_BCM_BT_TIMEOUT_MS, "rti-state-2");
    if (!NT_SUCCESS(status))
        return status;

    /*
     * RECORD IT. AppleBcmBtTelemetrySetRtiState existed and was never called
     * by anything, so every record this driver has ever written carried
     * RtiState = 0 -- including the 2026-08-01 record where the log line
     * immediately below had already printed and the record simultaneously said
     * "RTI state 0". That contradiction cost a reader a hypothesis: RtiState 0
     * next to eight readiness flags of 1 reads as a hardware precondition that
     * was never met, when it was only a field nobody wrote.
     */
    AppleBcmBtTelemetrySetRtiState(&Context->Telemetry,
                                   APPLE_BCM_BT_RTI_STATE_TWO);
    BT_LOG(DPFLTR_INFO_LEVEL, "%s",
          "stage=rti-ready RTI is in state 2; the control ring is live\n");
    return STATUS_SUCCESS;
}

/*
 * Push one manifest blob to the controller as a sequence of chunked vendor
 * HCI commands.
 *
 * THE BLOBS WERE VERIFIED AND THEN NEVER SENT.
 *
 * AppleBcmBtResolveFirmwareManifest resolves, SHA-pins and reads all four
 * roles, and AppleBcmBtBuildCalibrationCommand / AppleBcmBtBuildPtbCommand
 * have existed and been host-tested for as long -- but nothing called them
 * outside the test binary. hci_bcm4377.c sends both on every open, in
 * bcm4377_hci_setup (:1444-1468): bcm4388_send_calibration (:1204-1210, which
 * for this part unconditionally uses the BEAMFORMING blob -- "BCM4388 always
 * uses beamforming"), then bcm4378_send_ptb (:1282-1305). Without them the
 * radio comes up uncalibrated and without its regulatory data, which is a
 * controller that answers HCI but must not be transmitted from.
 *
 * The two failure policies differ, and ONE of the two is upstream's:
 *
 *   - calibration failure is fatal, and that is upstream's (:1450-1453).
 *
 *   - PTB failure is NOT fatal here, and that is a DELIBERATE DIVERGENCE, not
 *     upstream behaviour. This comment used to claim upstream ignores it,
 *     citing the "seems to always fail on more recent firmware versions (even
 *     in traces taken from the macOS driver)" note at :1247-1256 -- but that
 *     note belongs to bcm4377_send_ptb(), the SINGLE-SHOT 0xfd98 command used
 *     only by BCM4377. BCM4388's `.send_ptb` is bcm4378_send_ptb (:1283-1305),
 *     the chunked 0xfe0d variant, and it RETURNS the chunk error, which
 *     bcm4377_hci_setup then propagates (:1461-1463). On BCM4388 upstream is
 *     therefore FATAL on a PTB failure.
 *
 *     This driver continues anyway because a controller that answers HCI is
 *     worth having on the record even without its regulatory blob, and because
 *     the PTB push has never once run on this hardware -- failing the start on
 *     its first attempt would destroy exactly the evidence that would say why.
 *     The divergence is logged at WARNING and is the reason the radio must not
 *     be transmitted from until a PTB push is seen to succeed.
 */
static NTSTATUS
AppleBcmBtSendChunkedBlob(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                          PCUNICODE_STRING DirectoryPath,
                          const APPLE_BCM_BT_MANIFEST_ENTRY *Entry,
                          const char *RoleName, BOOLEAN IsPtb)
{
    const size_t chunkSize = IsPtb ? APPLE_BCM_BT_PTB_CHUNK_SIZE
                                   : APPLE_BCM_BT_CALIBRATION_CHUNK_SIZE;
    UCHAR command[APPLE_BCM_BT_MAX_HCI_COMMAND_SIZE];
    UCHAR event[APPLE_BCM_BT_MAX_EVENT_SIZE];
    PVOID blob = NULL;
    ULONG blobLength = 0;
    size_t chunks;
    size_t index;
    ULONG eventLength = 0;
    NTSTATUS status;

    status = AppleBcmBtReadVerifiedBlob(DirectoryPath, Entry, RoleName,
                                        APPLE_BCM_BT_BLOB_MAX_SIZE, &blob,
                                        &blobLength);
    if (!NT_SUCCESS(status))
        return status;

    chunks = AppleBcmBtChunkCount(blobLength, chunkSize);
    if (chunks == 0 || chunks > 0xffffu) {
        ExFreePoolWithTag(blob, APPLE_BCM_BT_POOL_TAG);
        return STATUS_INVALID_BUFFER_SIZE;
    }

    for (index = 0; index < chunks; index++) {
        const UCHAR *chunk = (const UCHAR *)blob + index * chunkSize;
        size_t remaining = blobLength - index * chunkSize;
        size_t thisChunk = remaining < chunkSize ? remaining : chunkSize;
        /* blocks_left counts the chunks AFTER this one (chunks - i - 1),
         * hci_bcm4377.c:1298 and :1179. */
        uint16_t blocksLeft = (uint16_t)(chunks - index - 1);
        size_t commandLength;

        commandLength =
            IsPtb ? AppleBcmBtBuildPtbCommand(command, sizeof(command), chunk,
                                              thisChunk, blocksLeft)
                  : AppleBcmBtBuildCalibrationCommand(command, sizeof(command),
                                                      chunk, thisChunk,
                                                      blocksLeft);
        if (commandLength == 0) {
            ExFreePoolWithTag(blob, APPLE_BCM_BT_POOL_TAG);
            return STATUS_INVALID_BUFFER_SIZE;
        }

        status = AppleBcmBtSendHciCommand(Context, command,
                                          (ULONG)commandLength, event,
                                          &eventLength, TRUE);
        if (NT_SUCCESS(status) &&
            (eventLength < 6 || event[0] != 0x0e || event[5] != 0x00))
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        if (!NT_SUCCESS(status)) {
            BT_LOG(DPFLTR_ERROR_LEVEL,
                  "stage=%hs chunk %lu/%lu failed: status=0x%x "
                  "(reply len=%lu code=0x%02x hci-status=0x%02x)\n",
                  RoleName, (ULONG)(index + 1), (ULONG)chunks, status,
                  eventLength, eventLength >= 1 ? event[0] : 0xffu,
                  eventLength >= 6 ? event[5] : 0xffu);
            ExFreePoolWithTag(blob, APPLE_BCM_BT_POOL_TAG);
            return status;
        }
    }

    BT_LOG(DPFLTR_INFO_LEVEL,
          "stage=%hs sent %lu bytes in %lu chunks, all acknowledged\n",
          RoleName, blobLength, (ULONG)chunks);
    ExFreePoolWithTag(blob, APPLE_BCM_BT_POOL_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmBtSendCalibrationAndPtb(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    WCHAR directoryBuffer[APPLE_BCM_BT_MANIFEST_PATH_MAX];
    UNICODE_STRING directory;
    USHORT rawChars = 0;
    uint8_t pathFlags = 0;
    uint8_t pathFailure = (uint8_t)AppleBcmBtManifestFailureNone;
    NTSTATUS status;
    NTSTATUS ptbStatus;

    if (!Context->FirmwareVerified)
        return STATUS_DEVICE_NOT_READY;

    /* Same normalised, NT-form-checked directory the manifest step used, from
     * the same helper. This used to be a third open-coded copy of the read,
     * which meant a registry value that only AppleBcmBtResolveFirmwareManifest
     * validated was spliced un-validated here. */
    status = AppleBcmBtQueryPackageDirectory(Context, directoryBuffer,
                                             sizeof(directoryBuffer),
                                             &directory, &rawChars, &pathFlags,
                                             &pathFailure);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=hci-calibration status=0x%x FirmwarePackagePath became "
              "unusable after manifest verification (cause=%u %hs)\n",
              status, (ULONG)pathFailure,
              AppleBcmBtTelemetryManifestFailureName(pathFailure));
        return status;
    }

    /* BCM4388 always uses the beamforming blob (hci_bcm4377.c:1204-1210). */
    status = AppleBcmBtSendChunkedBlob(
        Context, &directory, &Context->Manifest.BeamformingCalibration,
        "bluetooth_taurus_bf_calibration", FALSE);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=hci-calibration status=0x%x the controller rejected its "
              "beamforming calibration. Upstream treats this as fatal "
              "(hci_bcm4377.c:1450-1453) and so does this driver: an "
              "uncalibrated radio must not be handed to the Bluetooth stack\n",
              status);
        return status;
    }

    ptbStatus = AppleBcmBtSendChunkedBlob(Context, &directory,
                                          &Context->Manifest.Ptb,
                                          "bluetooth_ptb", TRUE);
    if (!NT_SUCCESS(ptbStatus)) {
        /* Deliberately non-fatal, and deliberately NOT what upstream does for
         * this part -- see the comment above AppleBcmBtSendChunkedBlob. */
        BT_LOG(DPFLTR_WARNING_LEVEL,
              "stage=hci-ptb status=0x%x the PTB push failed. Upstream is FATAL "
              "here for BCM4388 (bcm4378_send_ptb returns the chunk error and "
              "bcm4377_hci_setup propagates it, hci_bcm4377.c:1283-1305 and "
              ":1461-1463); the 'always fails on recent firmware' note at "
              ":1247-1256 is about the BCM4377-only single-shot 0xfd98 command "
              "and does NOT apply. This driver continues so that a controller "
              "which answers HCI still reaches the record, but the radio has no "
              "regulatory data and must not be transmitted from\n",
              ptbStatus);
    }

    return STATUS_SUCCESS;
}

/*
 * Minimum HCI initialisation that proves the controller is answering:
 * Reset (OGF 0x03 OCF 0x0003), Read Local Version Information (0x1001), the
 * calibration/PTB push, and Read BD_ADDR (0x1009). Opcodes are the Bluetooth
 * Core specification's, which hci_bcm4377.c relies on the shared Linux HCI
 * core to issue rather than spelling out itself. The order matches
 * hci_dev_setup_sync (HCI Reset) followed by bcm4377_hci_setup
 * (calibration, PTB, then bcm4377_check_bdaddr last).
 *
 * A firmware placeholder BD_ADDR is detected the same way
 * bcm4377_is_valid_bdaddr() does (hci_bcm4377.c:1398-1412).
 */
static NTSTATUS
AppleBcmBtRunHciInit(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    static const UCHAR reset[] = { 0x03, 0x0c, 0x00 };
    static const UCHAR readLocalVersion[] = { 0x01, 0x10, 0x00 };
    static const UCHAR readBdAddr[] = { 0x09, 0x10, 0x00 };
    UCHAR event[APPLE_BCM_BT_MAX_EVENT_SIZE];
    ULONG eventLength = 0;
    NTSTATUS status;

    status = AppleBcmBtSendHciCommand(Context, reset, sizeof(reset), event,
                                      &eventLength, TRUE);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=hci-reset status=0x%x HCI Reset got no Command Complete; "
              "the controller is not answering\n", status);
        return status;
    }
    /* Command Complete (0x0e): [code][plen][num_hci_cmd_pkts][opcode_lo]
     * [opcode_hi][status]. */
    if (eventLength < 6 || event[0] != 0x0e || event[5] != 0x00) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=hci-reset unexpected reply (len=%lu code=0x%02x "
              "status=0x%02x)\n",
              eventLength, event[0], eventLength >= 6 ? event[5] : 0xffu);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    BT_LOG(DPFLTR_INFO_LEVEL, "%s",
          "stage=hci-reset HCI Reset completed successfully\n");

    status = AppleBcmBtSendHciCommand(Context, readLocalVersion,
                                      sizeof(readLocalVersion), event,
                                      &eventLength, TRUE);
    if (NT_SUCCESS(status) && eventLength >= 14 && event[0] == 0x0e &&
        event[5] == 0x00) {
        /* ...[6]=HCI_Version [7..8]=HCI_Revision [9]=LMP_Version
         * [10..11]=Manufacturer [12..13]=LMP_Subversion */
        BT_LOG(DPFLTR_INFO_LEVEL,
              "stage=hci-version hci=%u lmp=%u manufacturer=0x%04x\n",
              event[6], event[9],
              (USHORT)(event[10] | ((USHORT)event[11] << 8)));
    } else {
        BT_LOG(DPFLTR_WARNING_LEVEL,
              "stage=hci-version Read Local Version Information did not "
              "answer cleanly (0x%x, len=%lu); continuing\n",
              status, eventLength);
    }

    /*
     * Calibration and PTB, in upstream's order and with upstream's failure
     * policies. Runs on the physical path only: the synthetic transport has
     * no manifest and no controller to calibrate.
     */
    if (Context->PhysicalDevice) {
        status = AppleBcmBtSendCalibrationAndPtb(Context);
        if (!NT_SUCCESS(status))
            return status;
    }

    status = AppleBcmBtSendHciCommand(Context, readBdAddr, sizeof(readBdAddr),
                                      event, &eventLength, TRUE);
    if (NT_SUCCESS(status) && eventLength >= 12 && event[0] == 0x0e &&
        event[5] == 0x00) {
        static const UCHAR zeroAddress[6] = { 0, 0, 0, 0, 0, 0 };

        RtlCopyMemory(Context->BdAddr, &event[6], 6);
        /*
         * TWO placeholders, not one.
         *
         * This used to test only for all-zero. bcm4377_is_valid_bdaddr()
         * (hci_bcm4377.c:1398-1412) tests for Broadcom's actual dummy,
         * 93:76:00:xx:<id_lo>:<id_hi>, where id is the CHIP id -- 0x4388 for
         * this part, NOT the PCI device id 0x5f72. A controller reporting
         * 93:76:00:xx:88:43 passed the all-zero test and would have been
         * handed to bthport as a genuine address, which is how two of these
         * machines end up with the same BD_ADDR on one network.
         */
        Context->BdAddrIsPlaceholder =
            (BOOLEAN)(RtlCompareMemory(Context->BdAddr, zeroAddress, 6) == 6 ||
                      AppleBcmBtIsPlaceholderBdAddr(
                          (const uint8_t *)Context->BdAddr,
                          Context->Variant != NULL ? Context->Variant->ChipId
                                                   : APPLE_BCM_BT_CHIP_ID));
        if (Context->BdAddrIsPlaceholder) {
            BT_LOG(DPFLTR_WARNING_LEVEL,
                  "stage=hci-bdaddr controller reports a firmware placeholder "
                  "BD_ADDR (%02x:%02x:%02x:%02x:%02x:%02x). The real address "
                  "lives in the ADT as /chosen/mac-address-bluetooth0 and must "
                  "be supplied by the platform; this driver will not invent "
                  "one\n",
                  Context->BdAddr[5], Context->BdAddr[4], Context->BdAddr[3],
                  Context->BdAddr[2], Context->BdAddr[1], Context->BdAddr[0]);
        } else {
            BT_LOG(DPFLTR_INFO_LEVEL,
                  "stage=hci-bdaddr BD_ADDR %02x:%02x:%02x:%02x:%02x:%02x\n",
                  Context->BdAddr[5], Context->BdAddr[4], Context->BdAddr[3],
                  Context->BdAddr[2], Context->BdAddr[1], Context->BdAddr[0]);
        }
    } else {
        BT_LOG(DPFLTR_WARNING_LEVEL,
              "stage=hci-bdaddr Read BD_ADDR did not answer cleanly (0x%x, "
              "len=%lu); continuing\n", status, eventLength);
    }

    /* Configure Broadcom SCO routing over HCI/PCIe rings (non-fatal). */
    InterlockedExchange(&Context->ScoRoutingConfigured, 0);
    if (Context->PhysicalDevice) {
        uint8_t scoCmd[8];
        size_t scoCmdLen = AppleBcmBtBuildWriteScoPcmIntParamCommand(
            scoCmd, sizeof(scoCmd), APPLE_BCM_BT_SCO_ROUTING_HCI);
        if (scoCmdLen > 0) {
            NTSTATUS scoStatus = AppleBcmBtSendHciCommand(
                Context, scoCmd, (ULONG)scoCmdLen, event, &eventLength, TRUE);
            if (NT_SUCCESS(scoStatus) && eventLength >= 6 &&
                event[0] == 0x0e && event[5] == 0x00) {
                InterlockedExchange(&Context->ScoRoutingConfigured, 1);
                BT_LOG(DPFLTR_INFO_LEVEL, "%s",
                       "stage=hci-sco-routing 0xFC1C SCO_Routing=HCI OK\n");
            } else {
                BT_LOG(DPFLTR_WARNING_LEVEL,
                       "stage=hci-sco-routing 0xFC1C status=0x%x hci=0x%02x\n",
                       scoStatus, eventLength >= 6 ? event[5] : 0xffu);
            }
        }
    }

    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ *
 * PrepareHardware: synthetic (unchanged from the validated baseline) and
 * physical (new).
 * ------------------------------------------------------------------ */

static NTSTATUS
AppleBcmBtPrepareHardwareSynthetic(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                                   WDFCMRESLIST ResourcesRaw,
                                   WDFCMRESLIST ResourcesTranslated)
{
    PCM_PARTIAL_RESOURCE_DESCRIPTOR memoryDescriptors[2] = { NULL, NULL };
    PCM_PARTIAL_RESOURCE_DESCRIPTOR bar0Descriptor;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR bar2Descriptor;
    uint32_t memoryLengths[2];
    size_t bar0Index;
    size_t bar2Index;
    ULONG memoryCount = 0;
    ULONG rawCount;
    ULONG translatedCount;
    ULONG index;
    NTSTATUS status;

    rawCount = WdfCmResourceListGetCount(ResourcesRaw);
    translatedCount = WdfCmResourceListGetCount(ResourcesTranslated);
    if (rawCount != translatedCount)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    for (index = 0; index < translatedCount; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDescriptor =
            WdfCmResourceListGetDescriptor(ResourcesRaw, index);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL || rawDescriptor == NULL)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (descriptor->Type != CmResourceTypeMemory)
            continue;
        if (rawDescriptor->Type != CmResourceTypeMemory || memoryCount >= 2 ||
            rawDescriptor->u.Memory.Length != descriptor->u.Memory.Length)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        memoryDescriptors[memoryCount] = descriptor;
        memoryLengths[memoryCount] = descriptor->u.Memory.Length;
        memoryCount++;
    }

    if (!AppleBcmBtClassifySyntheticBars(memoryLengths, memoryCount,
                                          &bar0Index, &bar2Index))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    bar0Descriptor = memoryDescriptors[bar0Index];
    bar2Descriptor = memoryDescriptors[bar2Index];
    Context->Bar0Length = bar0Descriptor->u.Memory.Length;
    Context->Bar2Length = bar2Descriptor->u.Memory.Length;
    Context->Bar0 = MmMapIoSpaceEx(bar0Descriptor->u.Memory.Start,
                                   Context->Bar0Length,
                                   PAGE_READWRITE | PAGE_NOCACHE);
    if (Context->Bar0 == NULL) {
        Context->Bar0Length = 0;
        Context->Bar2Length = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Context->Bar2 = MmMapIoSpaceEx(bar2Descriptor->u.Memory.Start,
                                   Context->Bar2Length,
                                   PAGE_READWRITE | PAGE_NOCACHE);
    if (Context->Bar2 == NULL) {
        MmUnmapIoSpace(Context->Bar0, Context->Bar0Length);
        Context->Bar0 = NULL;
        Context->Bar0Length = 0;
        Context->Bar2Length = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /*
     * The QEMU model is a BCM4388 and its device id is what
     * AppleBcmBtClassifySyntheticBars' exact 64 KiB / 8 MiB size match already
     * proves, so the variant is taken from the table rather than assigned by
     * hand -- and the up-front coverage gate now runs here too. It used to run
     * only on the physical path, which meant the synthetic path's very first
     * write, BAR2 + 0x400478, was protected by nothing but the size match.
     */
    Context->Variant = AppleBcmBtGetVariant(APPLE_BCM4388_BT_DEVICE_ID);
    if (Context->Variant == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Context->Bar2Offset = Context->Variant->Bar2Offset;
    if (!AppleBcmBtValidateBarCoverage(Context->Bar0Length,
                                      Context->Bar2Length,
                                      Context->Bar2Offset)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=bar-coverage synthetic BAR0=0x%lx BAR2=0x%lx do not cover "
              "the offsets this driver touches\n",
              Context->Bar0Length, Context->Bar2Length);
        MmUnmapIoSpace(Context->Bar2, Context->Bar2Length);
        MmUnmapIoSpace(Context->Bar0, Context->Bar0Length);
        Context->Bar2 = NULL;
        Context->Bar0 = NULL;
        Context->Bar2Length = 0;
        Context->Bar0Length = 0;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    status = AppleBcmBtBootstrapSynthetic(Context);
    if (!NT_SUCCESS(status)) {
        MmUnmapIoSpace(Context->Bar2, Context->Bar2Length);
        MmUnmapIoSpace(Context->Bar0, Context->Bar0Length);
        Context->Bar2 = NULL;
        Context->Bar0 = NULL;
        Context->Bar2Length = 0;
        Context->Bar0Length = 0;
        return status;
    }
    status = Context->ChildCreated ? STATUS_SUCCESS
                                   : AppleBcmBtCreateChild(Context);
    if (!NT_SUCCESS(status)) {
        MmUnmapIoSpace(Context->Bar2, Context->Bar2Length);
        MmUnmapIoSpace(Context->Bar0, Context->Bar0Length);
        Context->Bar2 = NULL;
        Context->Bar0 = NULL;
        Context->Bar2Length = 0;
        Context->Bar0Length = 0;
        Context->TransportReady = FALSE;
    } else
        AppleBcmBtStartBthxIo(Context);
    return status;
}

static BOOLEAN
AppleBcmBtRevokeHostWindow(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                           BOOLEAN StopRti)
{
    BOOLEAN revoked;
    ULONG rtiAfter = 0xffffffffu;

    if (!Context->VendorWindowsProgrammed)
        return TRUE;

    revoked =
        AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_SIZE, 0) &&
        AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_LO, 0) &&
        AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_HI, 0);
    if (revoked)
        Context->DartReleaseSafe = TRUE;
    if (revoked && StopRti)
        revoked = AppleBcmBtBar0Write32(Context,
                                        APPLE_BCM_BT_BAR0_RTI_CONTROL, 0);
    if (!revoked) {
        BT_LOG(DPFLTR_WARNING_LEVEL, "%s",
               "stage=teardown host-window revocation failed\n");
        return FALSE;
    }

    AppleBcmBtStallMs(10);
    if (!AppleBcmBtBar2Read32(Context, APPLE_BCM_BT_BAR2_RTI_STATUS,
                              &rtiAfter))
        rtiAfter = 0xffffffffu;
    AppleBcmBtTelemetrySetTeardownRtiStatus(&Context->Telemetry, rtiAfter);
    BT_LOG(DPFLTR_INFO_LEVEL,
           "stage=teardown host-window-revoked rti=0x%lx retained=%u\n",
           rtiAfter, StopRti ? 0u : 1u);
    return StopRti ? rtiAfter == 0u
                   : rtiAfter == APPLE_BCM_BT_RTI_STATE_TWO;
}

static VOID
AppleBcmBtReleaseDartResources(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    if (Context->ArenaReady && !Context->DartReleaseSafe) {
        BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "stage=teardown host DMA revocation was not confirmed; "
               "retaining the DART arena rather than retracting live PTEs\n");
        return;
    }
    if (Context->ArenaReady) {
        AppleBcmDartArenaDestroy(&Context->DartClient, &Context->Arena,
                                 "AppleBcmBluetooth");
        Context->ArenaReady = FALSE;
        Context->ContextVirtual = NULL;
        Context->ContextIova = 0;
        Context->AclH2dVirtual = NULL;
        Context->AclH2dIova = 0;
        Context->AclD2hVirtual = NULL;
        Context->AclD2hIova = 0;
        Context->FirmwareVirtual = NULL;
        Context->FirmwareIova = 0;
        Context->FirmwareLength = 0;
    }
    /*
     * UNCONDITIONAL, and that is a fix rather than a tidy-up.
     *
     * This used to be gated on Context->DartClientAcquired, so the ONE path
     * that matters -- the client target opened, the acquire then failed -- ran
     * no teardown at all. Two things were left behind every time, and this
     * driver's failure path is walked repeatedly by a device restart:
     *
     *   - the WDFIOTARGET, which is parented to the WDFDEVICE and therefore
     *     survives ReleaseHardware; the next PrepareHardware creates a second
     *     one;
     *   - the IoRegisterPlugPlayNotification registration, which is made
     *     against the DRIVER object and holds a pointer to this same
     *     APPLE_BCM_DART_CLIENT. AppleBcmDartClientOpen begins by zeroing that
     *     struct, so a stale callback could KeSetEvent an event that was being
     *     re-initialised underneath it, and the registrations accumulate one
     *     per failed start until the driver unloads with callbacks still
     *     armed.
     *
     * AppleBcmDartClientClose is idempotent and safe on a never-opened or
     * already-closed client (it tests Acquired, NotificationHandle and Target
     * individually), so calling it always is both correct and cheaper to
     * reason about than a flag that only tracked half the resource.
     */
    AppleBcmDartClientClose(&Context->DartClient, "AppleBcmBluetooth");
    Context->DartClientAcquired = FALSE;
    Context->DartReleaseSafe = FALSE;
}

static VOID
AppleBcmBtReleaseMappedResources(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    Context->VendorWindowsProgrammed = FALSE;
    if (Context->BusInterfaceAcquired)
        AppleBcmBtReleaseBusInterface(Context);
    if (Context->Bar2 != NULL) {
        MmUnmapIoSpace(Context->Bar2, Context->Bar2Length);
        Context->Bar2 = NULL;
        Context->Bar2Length = 0;
    }
    if (Context->Bar0 != NULL) {
        MmUnmapIoSpace(Context->Bar0, Context->Bar0Length);
        Context->Bar0 = NULL;
        Context->Bar0Length = 0;
    }
}

static VOID
AppleBcmBtCleanupPhysicalFailure(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    Context->TransportReady = FALSE;
    Context->ExtendedRingsReady = FALSE;
    Context->WarmTransportRetained = FALSE;
    Context->WarmFirmwareRebind = FALSE;
    (VOID)AppleBcmBtRevokeHostWindow(Context, TRUE);
    AppleBcmBtReleaseDartResources(Context);
    if (Context->ArenaReady)
        Context->WarmTransportRetained = TRUE;
    AppleBcmBtReleaseMappedResources(Context);
}

static NTSTATUS
AppleBcmBtPrepareHardwarePhysical(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                                  WDFCMRESLIST ResourcesRaw,
                                  WDFCMRESLIST ResourcesTranslated)
{
    PCM_PARTIAL_RESOURCE_DESCRIPTOR memoryDescriptors[2] = { NULL, NULL };
    PCM_PARTIAL_RESOURCE_DESCRIPTOR rawInterrupt = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR translatedInterrupt = NULL;
    ULONG memoryCount = 0;
    ULONG rawCount;
    ULONG translatedCount;
    ULONG index;
    size_t bar0Index;
    size_t bar2Index;
    LARGE_INTEGER interval;
    NTSTATUS status;

    Context->PhysicalDevice = TRUE;
    Context->WarmFirmwareRebind = FALSE;
    AppleBcmBtTelemetryInit(&Context->Telemetry,
                            AppleBcmBtTelemetryTransportPhysical);
    AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                AppleBcmBtStageTransportGateChecked,
                                STATUS_SUCCESS, 0);
    BT_LOG(DPFLTR_INFO_LEVEL, "%s",
          "stage=transport-gate-checked physical BCM4388 Bluetooth ID "
          "matched; entering physical bring-up\n");
    AppleBcmBtPersistTelemetry(Context);

    /*
     * Gates 1 and 2 of the five-gate MSI diagnosis, before anything else can
     * fail. Pure observation: the live devnode policy and the resources PnP
     * actually assigned. See AppleBcmCommon/AppleBcmInterruptDiag.h.
     */
    RtlZeroMemory(&Context->InterruptFacts, sizeof(Context->InterruptFacts));
    Context->InterruptPhaseEligible = FALSE;
    Context->InterruptPhaseComplete = FALSE;
    AppleBcmInterruptDiagReadPolicy(Context->Device, "AppleBcmBluetooth",
                                    &Context->InterruptFacts);
    AppleBcmInterruptDiagDescribeResources(ResourcesRaw, ResourcesTranslated,
                                           "AppleBcmBluetooth",
                                           &Context->InterruptFacts);

    rawCount = WdfCmResourceListGetCount(ResourcesRaw);
    translatedCount = WdfCmResourceListGetCount(ResourcesTranslated);
    if (rawCount != translatedCount) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=resource-classify status=0x%x raw/translated resource "
              "count mismatch (%lu vs %lu)\n",
              STATUS_DEVICE_CONFIGURATION_ERROR, rawCount, translatedCount);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    STATUS_DEVICE_CONFIGURATION_ERROR, 0);
        AppleBcmBtPersistTelemetry(Context);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (index = 0; index < translatedCount; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDescriptor =
            WdfCmResourceListGetDescriptor(ResourcesRaw, index);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL || rawDescriptor == NULL) {
            AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                        AppleBcmBtStageFailed,
                                        STATUS_DEVICE_CONFIGURATION_ERROR, 0);
            AppleBcmBtPersistTelemetry(Context);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (descriptor->Type == CmResourceTypeMemory) {
            if (memoryCount >= 2) {
                BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
                      "stage=resource-classify status=... more than two "
                      "memory resources; refusing to guess BAR identity\n");
                AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                            AppleBcmBtStageFailed,
                                            STATUS_DEVICE_CONFIGURATION_ERROR,
                                            0);
                AppleBcmBtPersistTelemetry(Context);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            memoryDescriptors[memoryCount++] = descriptor;
        } else if (descriptor->Type == CmResourceTypeInterrupt) {
            if (translatedInterrupt != NULL) {
                BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
                      "stage=resource-classify status=... more than one "
                      "interrupt resource assigned; docs require exactly "
                      "one MSI message\n");
                AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                            AppleBcmBtStageFailed,
                                            STATUS_DEVICE_CONFIGURATION_ERROR,
                                            0);
                AppleBcmBtPersistTelemetry(Context);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            rawInterrupt = rawDescriptor;
            translatedInterrupt = descriptor;
        }
    }

    if (!AppleBcmBtClassifyPhysicalBars(memoryCount, &bar0Index, &bar2Index)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=resource-classify status=0x%x expected exactly two "
              "memory resources (BAR0, BAR2), got %lu\n",
              STATUS_DEVICE_CONFIGURATION_ERROR, memoryCount);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    STATUS_DEVICE_CONFIGURATION_ERROR, 0);
        AppleBcmBtPersistTelemetry(Context);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    BT_LOG(DPFLTR_INFO_LEVEL,
          "stage=resources-classified bar0.length=0x%x bar2.length=0x%x "
          "interrupt=%s messageSignaled=%s\n",
          memoryDescriptors[bar0Index]->u.Memory.Length,
          memoryDescriptors[bar2Index]->u.Memory.Length,
          translatedInterrupt != NULL ? "present" : "absent",
          (translatedInterrupt != NULL &&
           (translatedInterrupt->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) != 0)
              ? "yes"
              : "no");
    AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                AppleBcmBtStageResourcesClassified,
                                STATUS_SUCCESS, 0);
    AppleBcmBtPersistTelemetry(Context);

    Context->Bar0Length = memoryDescriptors[bar0Index]->u.Memory.Length;
    Context->Bar2Length = memoryDescriptors[bar2Index]->u.Memory.Length;

    /*
     * THE BUS INTERFACE AND THE VARIANT COME BEFORE THE MAPPING, ON PURPOSE.
     *
     * Bar2Offset used to be assigned BCM4388's 0x200000 unconditionally, right
     * here, and the coverage gate below then validated the apertures against a
     * geometry nobody had confirmed belonged to this function. That is the same
     * shape as the three measured freezes: a number the driver KNEW rather than
     * one it ENUMERATED.
     *
     * Configuration space is the one thing that can always be read safely -- it
     * is answered by the host bridge whatever state the memory decodes are in
     * -- so identification happens first, from configuration dword 0x00, and
     * every per-part offset is taken from the variant it names. Neither
     * acquiring the interface nor mapping a BAR touches the device.
     */
    status = AppleBcmBtAcquireBusInterface(Context);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=bus-interface status=0x%x BUS_INTERFACE_STANDARD "
              "unavailable; cannot safely program vendor config windows or "
              "reset the function -- stopping\n",
              status);
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    status, 0);
        AppleBcmBtPersistTelemetry(Context);
        return status;
    }
    /* The telemetry stage for this is recorded below, after the mapping, so
     * that the persisted record still walks the documented acceptance sequence
     * (classified -> bars-mapped -> bus-interface-acquired) in order. The
     * ordering of the WORK changed; the ordering of the milestones did not. */
    BT_LOG(DPFLTR_INFO_LEVEL, "%s",
          "stage=bus-interface-acquired (early: the variant must be read from "
          "configuration space before any BAR offset is computed)\n");

    status = AppleBcmBtIdentifyVariant(Context);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    status, 0);
        AppleBcmBtPersistTelemetry(Context);
        return status;
    }
    Context->Bar2Offset = Context->Variant->Bar2Offset;

    Context->Bar0 = MmMapIoSpaceEx(
        memoryDescriptors[bar0Index]->u.Memory.Start, Context->Bar0Length,
        PAGE_READWRITE | PAGE_NOCACHE);
    Context->Bar2 = Context->Bar0 != NULL
                        ? MmMapIoSpaceEx(
                              memoryDescriptors[bar2Index]->u.Memory.Start,
                              Context->Bar2Length,
                              PAGE_READWRITE | PAGE_NOCACHE)
                        : NULL;
    if (Context->Bar0 == NULL || Context->Bar2 == NULL) {
        BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
              "stage=bar-map status=STATUS_INSUFFICIENT_RESOURCES "
              "MmMapIoSpaceEx failed\n");
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    STATUS_INSUFFICIENT_RESOURCES, 0);
        AppleBcmBtPersistTelemetry(Context);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /*
     * Coverage, not equality: the whole-driver high-water gate. Two independent
     * measurements of this function's BAR0 disagree -- 0x10000 from a live
     * write-all-ones/read-back and 0x8000 from Mu's PciBusDxe resource map --
     * and BOTH clear the highest BAR0 byte this driver touches (0x423c), so the
     * disagreement is recorded rather than resolved and neither figure is
     * hard-matched. drivers/AppleBcmWifi/README.md:83's "32 KiB" is
     * separately wrong about its provenance (it is brcmfmac's chosen map size).
     *
     * This gate is necessary and NOT sufficient: it is hand-maintained. The
     * per-access planner in AppleBcmBtBar0Plan/AppleBcmBtBar2Plan is what
     * actually cannot drift.
     */
    if (!AppleBcmBtValidateBarCoverage(Context->Bar0Length,
                                      Context->Bar2Length,
                                      Context->Bar2Offset)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=bar-coverage BAR0=0x%lx BAR2=0x%lx do not cover the "
              "offsets this driver must touch (BAR0 needs >=0x423c, BAR2 needs "
              ">=0x%lx). Refusing rather than reading outside an aperture\n",
              Context->Bar0Length, Context->Bar2Length,
              Context->Bar2Offset + 0x2004a0u);
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetTerminalGate(
            &Context->Telemetry, (uint8_t)AppleBcmBtTerminalGateBarCoverage);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    STATUS_DEVICE_CONFIGURATION_ERROR, 0);
        AppleBcmBtPersistTelemetry(Context);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    BT_LOG(DPFLTR_INFO_LEVEL, "%s", "stage=bars-mapped\n");
    AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageBarsMapped,
                                STATUS_SUCCESS, 0);
    AppleBcmBtPersistTelemetry(Context);

    AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                AppleBcmBtStageBusInterfaceAcquired,
                                STATUS_SUCCESS, 0);
    AppleBcmBtPersistTelemetry(Context);

    status = AppleBcmBtEnsureMemoryDecodeEnabled(Context, "pre-start-path");
    if (!NT_SUCCESS(status)) {
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                    AppleBcmBtStageFailed, status, 0);
        AppleBcmBtPersistTelemetry(Context);
        return status;
    }

    /* Classify through configuration space before the first BAR access. */
    AppleBcmBtProbeStartPath(Context);
    if (Context->WarmTransportRetained ||
        (!Context->WarmTransportRetained &&
         Context->StartPath == AppleBcmBtStartPathWarmRunning))
        AppleBcmBtTelemetrySetWarmRecovery(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtWarmRecoveryAttempted);
    if (Context->WarmTransportRetained &&
        Context->StartPath == AppleBcmBtStartPathCold) {
        /* A platform reset stopped the old DMA engine. The quarantined arena
         * can now be retracted and this same device object can cold-start. */
        Context->DartReleaseSafe = TRUE;
        AppleBcmBtReleaseDartResources(Context);
        Context->WarmTransportRetained = FALSE;
        BT_LOG(DPFLTR_INFO_LEVEL, "%s",
               "stage=start-path external reset made the retained DART arena "
               "safe to release; continuing with a cold start\n");
    }
    if (!Context->WarmTransportRetained &&
        Context->StartPath == AppleBcmBtStartPathWarmRunning) {
        Context->WarmFirmwareRebind = TRUE;
        BT_LOG(DPFLTR_INFO_LEVEL, "%s",
               "stage=start-path warm firmware has no retained device-object "
               "arena; will stop RTI with host DMA revoked and publish a "
               "fresh DART context\n");
    }
    if ((Context->WarmTransportRetained &&
         Context->StartPath != AppleBcmBtStartPathWarmRunning) ||
        (!Context->WarmTransportRetained &&
         !Context->WarmFirmwareRebind &&
         Context->StartPath != AppleBcmBtStartPathCold)) {
        AppleBcmBtPersistTelemetry(Context);
        status = STATUS_DEVICE_NOT_READY;
        AppleBcmBtTelemetrySetStartPathPrecondition(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtPreconditionWarmStateNotRetained);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                    AppleBcmBtStageFailed, status, 0);
        AppleBcmBtPersistTelemetry(Context);
        BT_LOG(DPFLTR_ERROR_LEVEL,
               "stage=start-path %hs cannot resume: retained=%u. A warm "
               "controller is usable only by the device object that owns its "
               "DART arena\n",
               AppleBcmBtStartPathName(Context->StartPath),
               Context->WarmTransportRetained ? 1u : 0u);
        AppleBcmBtCleanupPhysicalFailure(Context);
        return status;
    }

    if (Context->StartPath == AppleBcmBtStartPathCold) {
        /* Preserve the proven cold-attach settle from the working 0.28 path. */
        interval.QuadPart = -100 * 1000 * 10;
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }

    status = AppleBcmBtProgramConfigWindows(Context);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=config-windows status=0x%x vendor window programming "
              "failed\n",
              status);
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    status, 0);
        AppleBcmBtPersistTelemetry(Context);
        return status;
    }
    BT_LOG(DPFLTR_INFO_LEVEL, "%s", "stage=config-windows-programmed\n");
    AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                AppleBcmBtStageConfigWindowsProgrammed,
                                STATUS_SUCCESS, 0);
    AppleBcmBtPersistTelemetry(Context);

    /* Config-space window programming made this BAR access safe. */
    status = AppleBcmBtEnsureMemoryDecodeEnabled(Context, "pre-otp");
    if (!NT_SUCCESS(status)) {
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    status, 0);
        AppleBcmBtPersistTelemetry(Context);
        return status;
    }

    status = AppleBcmBtReadOtp(Context);
    AppleBcmBtTelemetrySetOtp(&Context->Telemetry,
                             Context->OtpValid ? Context->Otp.Stepping : "",
                             Context->OtpValid ? Context->Otp.Vendor : "",
                             Context->OtpValid);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    status, 0);
        AppleBcmBtPersistTelemetry(Context);
        return status;
    }
    AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageOtpParsed,
                                STATUS_SUCCESS, 0);
    AppleBcmBtPersistTelemetry(Context);

    status = AppleBcmBtResolveFirmwareManifest(Context);
    AppleBcmBtTelemetrySetManifest(&Context->Telemetry,
                                  Context->ManifestResolved,
                                  Context->FirmwareVerified);
    /*
     * The stage must not claim more than happened. This used to record
     * AppleBcmBtStageManifestResolved whenever firmware was not verified --
     * including when the manifest was never resolved at all -- so a record
     * whose Stage said 8 could mean "manifest resolved, a blob failed" OR
     * "the registry value was missing". Only claim the stage that was actually
     * reached; ManifestStatus/ManifestFailure carry the cause either way.
     */
    AppleBcmBtTelemetrySetStage(
        &Context->Telemetry,
        Context->FirmwareVerified   ? AppleBcmBtStageFirmwareVerified
        : Context->ManifestResolved ? AppleBcmBtStageManifestResolved
                                    : AppleBcmBtStageOtpParsed,
        status, 0);
    AppleBcmBtPersistTelemetry(Context);
    /* Deliberately not fatal here: we still want to log the interrupt and
     * DART gates below even when firmware is unavailable, since each is
     * independently useful diagnosis for a future run. */

    /*
     * A message-signaled interrupt is REQUIRED, not preferred.
     *
     * hci_bcm4377.c:2353-2358 refuses legacy interrupts outright: "Legacy
     * interrupts result in an IRQ storm because we don't know where the
     * interrupt mask and status registers for these chips are. MSIs are acked
     * automatically instead." A line-based interrupt on this function would be
     * level-triggered with no way to acknowledge or mask it at the device, so
     * connecting to one would livelock the machine. Refusing is the only safe
     * behaviour, and it is strictly better than the previous code, which merely
     * logged whether the resource happened to be message-signaled.
     */
    if (translatedInterrupt == NULL) {
        BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
              "stage=interrupt no interrupt resource was assigned. This "
              "function needs exactly one MSI message; without it there is no "
              "completion signal at all. Check the INF's "
              "[Device_InterruptPolicy] MSISupported=1 block and whether the "
              "platform is delivering MSI on this port\n");
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetTerminalGate(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtTerminalGateNoInterruptResource);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    STATUS_DEVICE_NOT_READY, 0);
        AppleBcmBtPersistTelemetry(Context);
        return STATUS_DEVICE_NOT_READY;
    }
    if ((translatedInterrupt->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) == 0) {
        BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
              "stage=interrupt the assigned interrupt is LINE-BASED, not "
              "message-signaled. Refusing to connect: this chip family has no "
              "known interrupt status or mask register, so a level-triggered "
              "line can never be acknowledged and would storm the machine "
              "(hci_bcm4377.c:2353-2357). Fix MSI assignment for this "
              "function rather than relaxing this check\n");
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetTerminalGate(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtTerminalGateLineBasedResource);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    STATUS_DEVICE_NOT_READY, 0);
        AppleBcmBtPersistTelemetry(Context);
        return STATUS_DEVICE_NOT_READY;
    }
    Context->MessageSignaledInterrupt = TRUE;

    {
        WDF_INTERRUPT_CONFIG interruptConfig;

        WDF_INTERRUPT_CONFIG_INIT(&interruptConfig, AppleBcmBtEvtInterruptIsr,
                                  AppleBcmBtEvtInterruptDpc);
        interruptConfig.InterruptRaw = rawInterrupt;
        interruptConfig.InterruptTranslated = translatedInterrupt;
        status = WdfInterruptCreate(Context->Device, &interruptConfig,
                                    WDF_NO_OBJECT_ATTRIBUTES,
                                    &Context->Interrupt);
        if (!NT_SUCCESS(status)) {
            BT_LOG(DPFLTR_ERROR_LEVEL,
                  "stage=interrupt status=0x%x WdfInterruptCreate failed\n",
                  status);
            AppleBcmBtCleanupPhysicalFailure(Context);
            AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                        AppleBcmBtStageFailed, status, 0);
            AppleBcmBtPersistTelemetry(Context);
            return status;
        }
        /*
         * Deliberately does NOT claim that a message interrupt is connected.
         * The framework has not connected anything yet -- it does that after
         * EvtDeviceD0Entry -- and
         * even once it has, IoConnectInterruptEx may have silently fallen back
         * to a line interrupt behind KMDF's FallBackServiceRoutine. The claim
         * that a message interrupt exists is only made in
         * AppleBcmBtStartInterruptDependentPhase(), from
         * WDF_INTERRUPT_INFO.MessageSignaled, which reflects the connect's
         * outcome rather than the resource's intent.
         */
        BT_LOG(DPFLTR_INFO_LEVEL, "%s",
              "stage=interrupt-created a message-signaled interrupt resource "
              "was accepted and a WDFINTERRUPT built for it; the framework "
              "connects it after D0Entry and the outcome is reported then\n");
        AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                    AppleBcmBtStageInterruptConnected,
                                    STATUS_SUCCESS, 0);
    }
    AppleBcmBtPersistTelemetry(Context);

    if (!Context->FirmwareVerified) {
        /*
         * This gate is the LAST thing to fail, not the first. The status it
         * returns -- STATUS_DEVICE_NOT_READY -- is what Device Manager and the
         * telemetry record used to show for any of five upstream manifest
         * failures, which made a live record say only "something about
         * firmware". Name the sub-cause here, and note that the telemetry
         * record carries it in ManifestFailure/ManifestRejectReason/
         * ManifestStatus, which the STATUS_DEVICE_NOT_READY below cannot
         * overwrite.
         */
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=firmware no verified firmware package is available; "
              "cannot boot the controller. manifest-failure=%u (%hs) role=%hs "
              "reject=%hs manifest-status=0x%x package-path-chars=%u "
              "path-flags=0x%02x. Stage a package with "
              "tools/stage-j414s-wireless-firmware.py resolve, convert it with "
              "tools/make-j414s-wireless-device-manifest.py, and point the "
              "driver's FirmwarePackagePath at its directory in NT form\n",
              (ULONG)Context->Telemetry.ManifestFailure,
              AppleBcmBtTelemetryManifestFailureName(
                  Context->Telemetry.ManifestFailure),
              AppleBcmBtManifestRoleName(
                  Context->Telemetry.ManifestFailureRole),
              AppleBcmBtManifestRejectReasonName(
                  Context->Telemetry.ManifestRejectReason),
              Context->Telemetry.ManifestStatus,
              (ULONG)Context->Telemetry.ManifestDirectoryChars,
              (ULONG)Context->Telemetry.ManifestPathFlags);
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetTerminalGate(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtTerminalGateFirmwareUnverified);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    STATUS_DEVICE_NOT_READY, 0);
        AppleBcmBtPersistTelemetry(Context);
        return STATUS_DEVICE_NOT_READY;
    }

    /* ---- DART client: the shared, reconciled contract ---- */
    {
        NTSTATUS openStatus;
        NTSTATUS acquireStatus = STATUS_UNSUCCESSFUL;

        /*
         * The two NTSTATUSes are kept apart. Folded together they produced the
         * 2026-08-01 record, which said only "0xC0000010 somewhere in the DART
         * path" -- and "the provider interface never appeared" and "the
         * provider answered and refused" need opposite repairs.
         */
        if (Context->WarmTransportRetained) {
            openStatus = STATUS_SUCCESS;
            acquireStatus = STATUS_SUCCESS;
            status = Context->DartClientAcquired && Context->ArenaReady &&
                             Context->ContextVirtual != NULL &&
                             Context->ContextIova != 0
                         ? STATUS_SUCCESS
                         : STATUS_INVALID_DEVICE_STATE;
        } else {
            openStatus = AppleBcmDartClientOpen(Context->Device,
                                                &Context->DartClient,
                                                "AppleBcmBluetooth");
            status = openStatus;
            if (NT_SUCCESS(status)) {
                acquireStatus = AppleBcmDartClientAcquire(
                    &Context->DartClient, APPLE_BCM_BT_DART_RID,
                    APPLE_BCM_BT_DART_SID, "AppleBcmBluetooth");
                status = acquireStatus;
            }
        }
        Context->DartClientAcquired = NT_SUCCESS(status);
        AppleBcmBtTelemetrySetDartClient(&Context->Telemetry,
                                        Context->DartClientAcquired);
        /*
         * Captured BEFORE the cleanup below, which closes the client. Every
         * value comes from the shared client library's own end-state rather
         * than being re-derived here, so Wi-Fi and Bluetooth cannot disagree
         * about what a given code means.
         */
        AppleBcmBtTelemetrySetDartOutcome(
            &Context->Telemetry, Context->DartClient.IoControlCode,
            Context->DartClient.RequestedRid, Context->DartClient.RequestedSid,
            Context->DartClient.LastStep,
            Context->DartClient.ReplyReceived ? 1 : 0,
            (int32_t)Context->DartClient.LastCoreStatus,
            Context->DartClient.ProviderFlags, (uint32_t)openStatus,
            (uint32_t)acquireStatus);
        AppleBcmBtTelemetrySetDartPartition(
            &Context->Telemetry, Context->DartClient.PartitionBase,
            Context->DartClient.PartitionLength,
            Context->DartClient.MsiDoorbellIova);
        AppleBcmBtTelemetrySetStage(
            &Context->Telemetry,
            Context->DartClientAcquired ? AppleBcmBtStageDartClientAcquired
                                        : AppleBcmBtStageFailed,
            status, 0);
        AppleBcmBtPersistTelemetry(Context);
        if (!Context->DartClientAcquired) {
            BT_LOG(DPFLTR_ERROR_LEVEL,
                  "stage=dart-client open=0x%x acquire=0x%x step=%u (%hs) "
                  "reply-received=%u core=%d rid=0x%x sid=%u ioctl=0x%08lx. "
                  "Every DMA address this controller could be given would "
                  "fault in m1n1's deny-all SID-1 domain, so bring-up stops "
                  "here rather than programming an address that cannot "
                  "translate\n",
                  openStatus, acquireStatus,
                  (ULONG)Context->DartClient.LastStep,
                  AppleBcmBtTelemetryDartStepName(
                      Context->DartClient.LastStep),
                  (ULONG)(Context->DartClient.ReplyReceived ? 1 : 0),
                  Context->DartClient.LastCoreStatus, APPLE_BCM_BT_DART_RID,
                  APPLE_BCM_BT_DART_SID,
                  (ULONG)Context->DartClient.IoControlCode);
            AppleBcmBtCleanupPhysicalFailure(Context);
            AppleBcmBtTelemetrySetTransportReady(&Context->Telemetry, FALSE);
            AppleBcmBtPersistTelemetry(Context);
            return status;
        }
    }

    /*
     * PrepareHardware stops here, one step short of touching the controller.
     *
     * Everything that remains -- the firmware DMA boot, the RTI handshake, the
     * HCI rings and HCI Reset -- waits on the controller to answer, and KMDF
     * has not connected this device's interrupt yet: it does that after
     * EvtDeviceD0Entry, immediately before EvtDeviceD0EntryPostInterruptsEnabled.
     * Running those waits here would guarantee they complete by polling, which
     * is exactly why every previous run reported "no MSI delivery within N ms"
     * regardless of whether MSI worked. That report was structural, not
     * measured.
     */
    /*
     * Last thing PrepareHardware does: prove the function is still on the bus
     * and still decoding. This is the observable that distinguishes "bring-up
     * worked" from "bring-up ran but the device left" -- the failure that a
     * raw Initiate FLR used to cause here, visible from physical ECAM as
     * ident=0xffffffff on both functions of the part.
     */
    status = AppleBcmBtVerifyFunctionPresent(Context,
                                             "prepare-hardware-complete");
    if (NT_SUCCESS(status))
        status = AppleBcmBtEnsureMemoryDecodeEnabled(
            Context, "prepare-hardware-complete");
    if (!NT_SUCCESS(status)) {
        AppleBcmBtCleanupPhysicalFailure(Context);
        AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                    status, 0);
        AppleBcmBtPersistTelemetry(Context);
        return status;
    }

    InterlockedExchange(&Context->BarGateClosed, 0);
    Context->SuspendedByD0Exit = FALSE;
    Context->InterruptPhaseEligible = TRUE;
    BT_LOG(DPFLTR_INFO_LEVEL, "%s",
          "stage=prepare-hardware-complete function still answers config "
          "cycles and still decodes memory. BARs mapped, OTP parsed, firmware "
          "verified, DART client acquired. Firmware boot, RTI and HCI are "
          "deferred to D0EntryPostInterruptsEnabled so they run with the "
          "interrupt actually connected\n");
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ *
 * Phase 2: the half of bring-up that requires a connected interrupt
 *
 * Runs from EvtDeviceD0EntryPostInterruptsEnabled. Three things are true
 * here that were false in PrepareHardware:
 *
 *   - WDF_INTERRUPT_INFO.MessageSignaled reflects what IoConnectInterruptEx
 *     actually did, so a silent fallback to a line interrupt is visible.
 *   - pci.sys has finished programming the endpoint's MSI capability, so
 *     reading it back answers "did anything ever request a message interrupt"
 *     from the one register that cannot lie.
 *   - A completion can genuinely arrive as an interrupt, so the bounded poll
 *     fallback becomes a real fallback rather than the only possible path.
 * ------------------------------------------------------------------ */

static VOID
AppleBcmBtResetRetainedRings(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    static const uint8_t completionRings[] = { 1, 2, 3, 4 };
    static const uint8_t transferRings[] = {
        AppleBcmBtHciH2D, AppleBcmBtHciD2H, AppleBcmBtScoH2D,
        AppleBcmBtScoD2H, AppleBcmBtAclH2D, AppleBcmBtAclD2H,
    };
    APPLE_BCM_BT_RING_STATE *state = (APPLE_BCM_BT_RING_STATE *)
        AppleBcmBtDmaVirtual(Context, APPLE_BCM_BT_RING_STATE_OFFSET);
    size_t index;

    for (index = 0;
         index < sizeof(completionRings) / sizeof(completionRings[0]); index++) {
        const APPLE_BCM_BT_COMPLETION_RING_CONFIG *config =
            AppleBcmBtGetCompletionRingConfig(completionRings[index]);

        state->CompletionHead[completionRings[index]] = 0;
        state->CompletionTail[completionRings[index]] = 0;
        if (config != NULL)
            RtlZeroMemory(
                AppleBcmBtDmaVirtual(Context, config->RingOffset),
                config->EntryCount *
                    (sizeof(APPLE_BCM_BT_COMPLETION_ENTRY) + config->FooterSize));
    }
    for (index = 0; index < sizeof(transferRings) / sizeof(transferRings[0]);
         index++) {
        const APPLE_BCM_BT_TRANSFER_RING_CONFIG *config =
            AppleBcmBtGetTransferRingConfig(transferRings[index]);

        state->TransferHead[transferRings[index]] = 0;
        state->TransferTail[transferRings[index]] = 0;
        if (config != NULL && config->RingOffset != 0)
            RtlZeroMemory(
                AppleBcmBtDmaVirtual(Context, config->RingOffset),
                config->EntryCount *
                    (sizeof(APPLE_BCM_BT_TRANSFER_ENTRY) + config->FooterSize));
    }

    WdfSpinLockAcquire(Context->EventLock);
    Context->EventQueue.Read = Context->EventQueue.Write = 0;
    Context->AclRxQueue.Read = Context->AclRxQueue.Write = 0;
    WdfSpinLockRelease(Context->EventLock);

    WdfSpinLockAcquire(Context->InterruptLock);
    Context->ControlAckPending = FALSE;
    Context->ControlAckFailed = FALSE;
    Context->CommandPending = FALSE;
    Context->CommandPendingOpcode = 0;
    Context->CommandResponseLength = 0;
    Context->CommandSuppressPublish = FALSE;
    Context->CommandSentQpc = 0;
    Context->PendingEventLength = 0;
    RtlZeroMemory(Context->HostCommands, sizeof(Context->HostCommands));
    RtlZeroMemory(&Context->ScoLink, sizeof(Context->ScoLink));
    RtlZeroMemory(&Context->ScoHostConfig, sizeof(Context->ScoHostConfig));
    Context->ScoRxTail = Context->ScoRxHead;
    KeClearEvent(&Context->ControlAckEvent);
    KeClearEvent(&Context->CommandEvent);
    WdfSpinLockRelease(Context->InterruptLock);
    Context->ExtendedRingsReady = FALSE;
    Context->HciGeneration++;
    if (Context->HciGeneration == 0)
        Context->HciGeneration = 1;
    AppleBcmDartArenaWriteBarrier();
}

static NTSTATUS
AppleBcmBtResumeRetainedTransport(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    ULONG bootstage;
    ULONG rtiStatus;
    ULONG contextLo;
    ULONG contextHi;
    ULONGLONG firmwareContext;

    if (!Context->WarmTransportRetained || !Context->ArenaReady ||
        !Context->DartClientAcquired || Context->ContextVirtual == NULL ||
        Context->ContextIova == 0 || Context->ControlGeneration == 0)
        return STATUS_INVALID_DEVICE_STATE;
    if (!AppleBcmBtBar2Read32(Context, APPLE_BCM_BT_BAR2_BOOTSTAGE,
                              &bootstage) ||
        !AppleBcmBtBar2Read32(Context, APPLE_BCM_BT_BAR2_RTI_STATUS,
                              &rtiStatus) ||
        !AppleBcmBtBar2Read32(Context, APPLE_BCM_BT_BAR2_CONTEXT_LO,
                              &contextLo) ||
        !AppleBcmBtBar2Read32(Context, APPLE_BCM_BT_BAR2_CONTEXT_HI,
                              &contextHi))
        return AppleBcmBtBarRefusalStatus();

    firmwareContext = ((ULONGLONG)contextHi << 32) | contextLo;
    if (bootstage != APPLE_BCM_BT_BOOTSTAGE_BOOTED ||
        rtiStatus != APPLE_BCM_BT_RTI_STATE_TWO ||
        firmwareContext != Context->ContextIova) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
               "stage=warm-resume retained context mismatch: boot=%lu rti=%lu "
               "firmware-context=0x%llx retained-context=0x%llx\n",
               bootstage, rtiStatus, (unsigned long long)firmwareContext,
               (unsigned long long)Context->ContextIova);
        return STATUS_DEVICE_NOT_READY;
    }
    AppleBcmBtTelemetrySetWarmRecovery(
        &Context->Telemetry,
        (uint8_t)AppleBcmBtWarmRecoveryContextValidated);

    AppleBcmBtResetRetainedRings(Context);
    Context->DartReleaseSafe = FALSE;
    if (!AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_RTI_WINDOW_LO, 0) ||
        !AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_RTI_WINDOW_HI, 0) ||
        !AppleBcmBtBar2Write32(Context, APPLE_BCM_BT_BAR2_RTI_WINDOW_SIZE,
                               APPLE_BCM_BT_DEVICE_DMA_MASK) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_LO, 0) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_HI, 0) ||
        !AppleBcmBtBar0Write32(Context, APPLE_BCM_BT_BAR0_HOST_WINDOW_SIZE,
                               APPLE_BCM_BT_DEVICE_DMA_MASK))
        return AppleBcmBtBarRefusalStatus();

    AppleBcmBtTelemetrySetRtiState(&Context->Telemetry,
                                   APPLE_BCM_BT_RTI_STATE_TWO);
    AppleBcmBtTelemetrySetWarmRecovery(
        &Context->Telemetry,
        (uint8_t)AppleBcmBtWarmRecoveryHostWindowProgrammed);
    BT_LOG(DPFLTR_INFO_LEVEL,
           "stage=warm-resume retained context 0x%llx reopened\n",
           (unsigned long long)Context->ContextIova);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmBtConfigReadThunk(PVOID Context, ULONG Offset, PULONG Value)
{
    return AppleBcmBtConfigRead32((PAPPLE_BCM_BT_DEVICE_CONTEXT)Context, Offset,
                                  Value);
}

static NTSTATUS
AppleBcmBtStartInterruptDependentPhase(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    BOOLEAN warmResume = Context->WarmTransportRetained;
    BOOLEAN warmRebind = Context->WarmFirmwareRebind;
    NTSTATUS status;

    /*
     * Phase 2 runs in a different callback from PrepareHardware, so anything
     * could have happened to this function in between -- a D-state cycle, a
     * PnP resource rebalance, or the chip-wide ChipCommon watchdog reset that
     * AppleBcmWifi is allowed to issue on its recovery path (it is fn0 of this
     * same die). Firmware boot below is all BAR2/BAR0 traffic, so re-check the
     * decodes here rather than inheriting PrepareHardware's finding.
     */
    status = AppleBcmBtEnsureMemoryDecodeEnabled(Context, "pre-firmware-boot");
    if (!NT_SUCCESS(status))
        return status;

    /* Gate 3: what the connect actually produced, not what was asked for. */
    AppleBcmInterruptDiagDescribeConnected(Context->Interrupt,
                                           "AppleBcmBluetooth",
                                           &Context->InterruptFacts);
    Context->MessageSignaledInterrupt =
        Context->InterruptFacts.ConnectedInfoValid &&
        Context->InterruptFacts.ConnectedMessageSignaled;

    /*
     * Gate 4: what pci.sys actually programmed into this function, compared
     * against the doorbell IOVA the DART provider reported for THIS boot.
     */
    (VOID)AppleBcmInterruptDiagReportMsi(
        AppleBcmBtConfigReadThunk, Context,
        Context->DartClientAcquired ? Context->DartClient.MsiDoorbellIova : 0,
        "AppleBcmBluetooth", &Context->InterruptFacts);

    /*
     * hci_bcm4377.c:2353-2358 refuses legacy interrupts outright, because this
     * chip family has no known interrupt status or mask register and a
     * level-triggered line could never be acknowledged. PrepareHardware already
     * refused a line-based RESOURCE; this is the second, independent check
     * against a connect that silently became line-based anyway. Continuing
     * would arm a device whose interrupt cannot be masked or acknowledged.
     */
    if (Context->InterruptFacts.ConnectedInfoValid &&
        !Context->InterruptFacts.ConnectedMessageSignaled) {
        BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
              "stage=interrupt-connected status=STATUS_DEVICE_NOT_READY the "
              "framework connected a LINE-BASED interrupt even though the "
              "assigned resource was message-signaled. IoConnectInterruptEx "
              "fell back silently. Refusing to boot the controller: an "
              "unmaskable level-triggered line on this part would storm the "
              "machine (hci_bcm4377.c:2353-2357)\n");
        AppleBcmBtTelemetrySetTerminalGate(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtTerminalGateLineBasedConnect);
        AppleBcmBtTelemetrySetStartPathPrecondition(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtPreconditionInterruptNotMessageSignaled);
        AppleBcmBtPersistTelemetry(Context);
        return STATUS_DEVICE_NOT_READY;
    }

    if (warmResume) {
        status = AppleBcmBtResumeRetainedTransport(Context);
        if (!NT_SUCCESS(status))
            goto FailAfterDart;
    } else {
        /* Read the verified firmware, map a fresh arena, and boot. */
        WCHAR directoryBuffer[APPLE_BCM_BT_MANIFEST_PATH_MAX];
        UNICODE_STRING directory;
        USHORT rawChars = 0;
        uint8_t pathFlags = 0;
        uint8_t pathFailure = (uint8_t)AppleBcmBtManifestFailureNone;
        PVOID firmware = NULL;
        ULONG firmwareLength = 0;

        /* Same helper, same trimming, same NT-form check as the manifest step:
         * this was a second open-coded read that spliced the raw registry
         * string onto a role path without any of them. */
        status = AppleBcmBtQueryPackageDirectory(
            Context, directoryBuffer, sizeof(directoryBuffer), &directory,
            &rawChars, &pathFlags, &pathFailure);
        if (!NT_SUCCESS(status)) {
            BT_LOG(DPFLTR_ERROR_LEVEL,
                  "stage=firmware status=0x%x FirmwarePackagePath became "
                  "unusable after manifest verification (cause=%u %hs)\n",
                  status, (ULONG)pathFailure,
                  AppleBcmBtTelemetryManifestFailureName(pathFailure));
            goto FailAfterDart;
        }
        status = AppleBcmBtReadVerifiedBlob(
            &directory, &Context->Manifest.Firmware, "bluetooth_firmware",
            APPLE_BCM_BT_FIRMWARE_MAX_SIZE, &firmware, &firmwareLength);
        if (!NT_SUCCESS(status))
            goto FailAfterDart;

        if (warmRebind) {
            status = AppleBcmBtStopWarmRti(Context);
            if (!NT_SUCCESS(status)) {
                ExFreePoolWithTag(firmware, APPLE_BCM_BT_POOL_TAG);
                goto FailAfterDart;
            }
        }

        status = AppleBcmBtSetupDartArena(Context, firmwareLength);
        if (!NT_SUCCESS(status)) {
            ExFreePoolWithTag(firmware, APPLE_BCM_BT_POOL_TAG);
            goto FailAfterDart;
        }

        status = warmRebind
                     ? AppleBcmBtOpenFreshHostWindow(Context)
                     : AppleBcmBtBootFirmware(Context, firmware,
                                              firmwareLength);
        ExFreePoolWithTag(firmware, APPLE_BCM_BT_POOL_TAG);
        AppleBcmBtTelemetrySetStage(
            &Context->Telemetry,
            NT_SUCCESS(status) ? AppleBcmBtStageFirmwareVerified
                               : AppleBcmBtStageFailed,
            status, 0);
        AppleBcmBtPersistTelemetry(Context);
        if (!NT_SUCCESS(status))
            goto FailAfterDart;
    }

    if (!warmResume) {
        status = AppleBcmBtSetupRti(Context);
        if (!NT_SUCCESS(status))
            goto FailAfterDart;
        if (warmRebind)
            AppleBcmBtTelemetrySetWarmRecovery(
                &Context->Telemetry,
                (uint8_t)AppleBcmBtWarmRecoveryFreshContext);
        Context->ControlGeneration = 1;
        Context->HciGeneration = 1;
    }
    status = AppleBcmBtSetupHciRings(Context);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=hci-rings status=0x%x control/HCI ring creation failed\n",
              status);
        goto FailAfterDart;
    }
    Context->TransportReady = TRUE;
    AppleBcmBtTelemetrySetTransportReady(&Context->Telemetry, TRUE);
    AppleBcmBtStartPollTimer(Context);
    AppleBcmBtPersistTelemetry(Context);

    /* ---- Prove the controller answers HCI ---- */
    status = AppleBcmBtRunHciInit(Context);
    if (!NT_SUCCESS(status)) {
        Context->TransportReady = FALSE;
        AppleBcmBtTelemetrySetTransportReady(&Context->Telemetry, FALSE);
        goto FailAfterDart;
    }

    /* ---- SCO + ACL rings (best effort, as on the synthetic path) ---- */
    AppleBcmBtSetupExtendedRings(Context);
    if (warmResume) {
        AppleBcmBtTelemetrySetWarmRecovery(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtWarmRecoveryRingsReady);
        Context->WarmTransportRetained = FALSE;
    } else if (warmRebind) {
        AppleBcmBtTelemetrySetWarmRecovery(
            &Context->Telemetry,
            (uint8_t)AppleBcmBtWarmRecoveryFreshRingsReady);
        Context->WarmFirmwareRebind = FALSE;
    }

    /*
     * Publish the HCI child PDO. Without it the transport can be perfectly
     * healthy and Windows still has no Bluetooth: nothing binds
     * MS_BTHX_BTHMINI, so bthport never sees a controller. The synthetic path
     * has always done this (AppleBcmBtPrepareHardwareSynthetic); the physical
     * path never did, which meant even a fully working controller would have
     * looked like "Bluetooth is missing" rather than like a driver bug.
     *
     * It is published only after HCI Reset / Read Local Version / Read BD_ADDR
     * have all answered, so the child is never offered for a controller that
     * has not proven it responds. Failure is logged and NOT fatal: a live
     * transport with no child is still worth keeping for diagnosis, and
     * tearing down a booted controller to punish a PDO failure would destroy
     * the evidence.
     */
    if (!Context->ChildCreated) {
        NTSTATUS childStatus = AppleBcmBtCreateChild(Context);

        if (!NT_SUCCESS(childStatus)) {
            BT_LOG(DPFLTR_ERROR_LEVEL,
                  "stage=hci-child status=0x%x the HCI child PDO could not be "
                  "created. The transport is up and answering, but nothing "
                  "will bind MS_BTHX_BTHMINI, so Windows will report no "
                  "Bluetooth radio at all\n",
                  childStatus);
        } else {
            BT_LOG(DPFLTR_INFO_LEVEL, "%s",
                  "stage=hci-child APPLEBCM\\BCM4388_HCI published; the "
                  "Windows Bluetooth stack can now bind this controller\n");
        }
    }

    BT_LOG(DPFLTR_INFO_LEVEL,
          "stage=complete physical BCM4388 Bluetooth transport is up: "
          "firmware booted, RTI in state 2, HCI answering. Interrupts "
          "delivered: %ld (polled fallback used: %d)\n",
          Context->InterruptCount, Context->PolledFallbackUsed);
    AppleBcmBtTelemetrySetStage(&Context->Telemetry,
                                AppleBcmBtStageTransportReady, STATUS_SUCCESS,
                                0);
    AppleBcmBtPersistTelemetry(Context);
    AppleBcmBtStartBthxIo(Context);
    AppleBcmBtHfpAcxStart(Context);
    return STATUS_SUCCESS;

FailAfterDart:
    AppleBcmBtCleanupPhysicalFailure(Context);
    AppleBcmBtTelemetrySetStage(&Context->Telemetry, AppleBcmBtStageFailed,
                                status, 0);
    AppleBcmBtTelemetrySetTransportReady(&Context->Telemetry, FALSE);
    AppleBcmBtPersistTelemetry(Context);
    return status;
}

static NTSTATUS
AppleBcmBtColdReattachInPlace(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    NTSTATUS openStatus;
    NTSTATUS acquireStatus = STATUS_UNSUCCESSFUL;
    NTSTATUS status;

    if (!Context->FirmwareVerified || Context->Bar0 == NULL ||
        Context->Bar2 == NULL || !Context->BusInterfaceAcquired)
        return STATUS_INVALID_DEVICE_STATE;

    InterlockedExchange(&Context->BarGateClosed, 1);
    Context->VendorWindowsProgrammed = FALSE;
    Context->TransportReady = FALSE;
    Context->ExtendedRingsReady = FALSE;
    Context->WarmTransportRetained = FALSE;
    Context->WarmFirmwareRebind = FALSE;
    Context->PollTimerBackedOff = FALSE;
    Context->LastBootstage = 0;
    Context->LastRtiStatus = 0;
    Context->AclGeneration = 1;
    Context->ScoGeneration = 1;

    WdfSpinLockAcquire(Context->EventLock);
    Context->EventQueue.Read = Context->EventQueue.Write = 0;
    Context->AclRxQueue.Read = Context->AclRxQueue.Write = 0;
    WdfSpinLockRelease(Context->EventLock);

    WdfSpinLockAcquire(Context->InterruptLock);
    Context->ControlAckPending = FALSE;
    Context->ControlAckFailed = FALSE;
    Context->CommandPending = FALSE;
    Context->CommandPendingOpcode = 0;
    Context->CommandResponseLength = 0;
    Context->CommandSuppressPublish = FALSE;
    Context->CommandSentQpc = 0;
    Context->PendingEventLength = 0;
    RtlZeroMemory(Context->HostCommands, sizeof(Context->HostCommands));
    KeClearEvent(&Context->ControlAckEvent);
    KeClearEvent(&Context->CommandEvent);
    KeClearEvent(&Context->BootEvent);
    WdfSpinLockRelease(Context->InterruptLock);

    /*
     * Cold S4 / D3cold PERST# stopped DMA and cleared the vendor config
     * windows. Release the stale DART arena/client and re-acquire a fresh
     * client so AppleDart restores the DART L1 tables on demand without
     * surprise-removing fn1 (which shares the BCM4388 die with Wi-Fi fn0).
     */
    Context->DartReleaseSafe = TRUE;
    AppleBcmBtReleaseDartResources(Context);

    openStatus = AppleBcmDartClientOpen(Context->Device, &Context->DartClient,
                                        "AppleBcmBluetooth");
    status = openStatus;
    if (NT_SUCCESS(status)) {
        acquireStatus = AppleBcmDartClientAcquire(
            &Context->DartClient, APPLE_BCM_BT_DART_RID,
            APPLE_BCM_BT_DART_SID, "AppleBcmBluetooth");
        status = acquireStatus;
    }
    Context->DartClientAcquired = NT_SUCCESS(status);
    AppleBcmBtTelemetrySetDartClient(&Context->Telemetry,
                                     Context->DartClientAcquired);
    AppleBcmBtTelemetrySetDartOutcome(
        &Context->Telemetry, Context->DartClient.IoControlCode,
        Context->DartClient.RequestedRid, Context->DartClient.RequestedSid,
        Context->DartClient.LastStep,
        Context->DartClient.ReplyReceived ? 1 : 0,
        (int32_t)Context->DartClient.LastCoreStatus,
        Context->DartClient.ProviderFlags, (uint32_t)openStatus,
        (uint32_t)acquireStatus);
    AppleBcmBtTelemetrySetDartPartition(
        &Context->Telemetry, Context->DartClient.PartitionBase,
        Context->DartClient.PartitionLength,
        Context->DartClient.MsiDoorbellIova);
    if (!Context->DartClientAcquired) {
        AppleBcmBtReleaseDartResources(Context);
        BT_LOG(DPFLTR_ERROR_LEVEL,
               "stage=d0-cold-reattach DART re-acquire failed open=0x%x "
               "acquire=0x%x\n",
               openStatus, acquireStatus);
        return status;
    }

    AppleBcmBtStallMs(50);

    if (AppleBcmBtReadVendorWindowMask(Context) ==
        APPLE_BCM_BT_CONFIG_WINDOW_ALL) {
        Context->VendorWindowsProgrammed = TRUE;
        status = STATUS_SUCCESS;
    } else {
        status = AppleBcmBtProgramConfigWindows(Context);
    }
    if (!NT_SUCCESS(status)) {
        AppleBcmBtReleaseDartResources(Context);
        BT_LOG(DPFLTR_ERROR_LEVEL,
               "stage=d0-cold-reattach config windows failed 0x%x\n", status);
        return status;
    }

    status = AppleBcmBtEnsureMemoryDecodeEnabled(Context, "d0-cold-reattach");
    if (!NT_SUCCESS(status)) {
        AppleBcmBtReleaseDartResources(Context);
        return status;
    }

    InterlockedExchange(&Context->BarGateClosed, 0);
    InterlockedExchange(&Context->PollStopping, 0);
    Context->StartPath = AppleBcmBtStartPathCold;

    status = AppleBcmBtStartInterruptDependentPhase(Context);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
               "stage=d0-cold-reattach interrupt-dependent phase failed 0x%x\n",
               status);
        return status;
    }

    BT_LOG(DPFLTR_INFO_LEVEL, "%s",
           "stage=d0-cold-reattach in-place S4 cold boot succeeded on existing "
           "PDO without surprise removal\n");
    return STATUS_SUCCESS;
}

static VOID
AppleBcmBtSanitizeS4LinkPm(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    ULONG capPtr = 0;
    ULONG off;
    ULONG steps;

    if (!Context->BusInterfaceAcquired)
        return;
    if (!NT_SUCCESS(AppleBcmBtConfigRead32(Context, 0x34u, &capPtr)))
        return;
    off = capPtr & 0xfcu;
    for (steps = 0; steps < 48u && off >= 0x40u && off < 0xfcu; steps++) {
        ULONG hdr = 0xffffffffu;
        ULONG capId;
        ULONG nextOff;

        if (!NT_SUCCESS(AppleBcmBtConfigRead32(Context, off, &hdr)) ||
            hdr == 0u || hdr == 0xffffffffu)
            break;
        capId = hdr & 0xffu;
        nextOff = (hdr >> 8) & 0xfcu;
        if (capId == 0x01u) {
            ULONG pmcsr = 0xffffffffu;
            if (NT_SUCCESS(AppleBcmBtConfigRead32(Context, off + 4u, &pmcsr)) &&
                pmcsr != 0xffffffffu && (pmcsr & 0x3u) == 0u &&
                (pmcsr & 0x8100u) != 0u) {
                ULONG cleared = (pmcsr & ~0x0103u) | 0x8000u;
                (VOID)AppleBcmBtConfigWrite32(Context, off + 4u, cleared);
            }
        } else if (capId == 0x10u) {
            ULONG linkCtrl = 0xffffffffu;
            if (NT_SUCCESS(AppleBcmBtConfigRead32(Context, off + 0x10u,
                                                  &linkCtrl)) &&
                linkCtrl != 0xffffffffu && (linkCtrl & 0x3u) != 0u) {
                (VOID)AppleBcmBtConfigWrite32(Context, off + 0x10u,
                                              linkCtrl & ~0x3u);
            }
        }
        if (nextOff == 0u || nextOff == off)
            break;
        off = nextOff;
    }
}

NTSTATUS
AppleBcmBtEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context = AppleBcmBtGetContext(Device);

    UNREFERENCED_PARAMETER(PreviousState);

    if (context->SyntheticDevice || !context->BusInterfaceAcquired)
        return STATUS_SUCCESS;

    AppleBcmBtSanitizeS4LinkPm(context);

    if (context->InterruptPhaseEligible && context->InterruptPhaseComplete &&
        context->SuspendedByD0Exit) {
        NTSTATUS presentStatus =
            AppleBcmBtVerifyFunctionPresent(context, "d0-entry");
        if (NT_SUCCESS(presentStatus))
            presentStatus =
                AppleBcmBtEnsureMemoryDecodeEnabled(context, "d0-entry");
        if (NT_SUCCESS(presentStatus)) {
            ULONG windowMask = AppleBcmBtReadVendorWindowMask(context);
            if (windowMask != APPLE_BCM_BT_CONFIG_WINDOW_ALL) {
                /*
                 * Cold S4 / D3cold PERST# cleared fn1's Broadcom vendor config
                 * windows (0x70/0x74/0x78/0x80/0x84/0x88). Restore them early
                 * in EvtDeviceD0Entry (before sibling fn0's post-interrupts
                 * firmware download) while keeping BarGateClosed=1 until
                 * AppleBcmBtColdReattachInPlace runs in
                 * EvtDeviceD0EntryPostInterruptsEnabled.
                 */
                context->ColdS4ResumePending = TRUE;
                if (NT_SUCCESS(AppleBcmBtProgramConfigWindows(context))) {
                    BT_LOG(DPFLTR_INFO_LEVEL,
                           "stage=d0-entry restored fn1 vendor config windows "
                           "early after S4 (old mask=0x%02lx)\n",
                           windowMask);
                }
            }
        }
    }

    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmBtEvtD0EntryPostInterruptsEnabled(WDFDEVICE Device,
                                          WDF_POWER_DEVICE_STATE PreviousState)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context = AppleBcmBtGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    if (context->SyntheticDevice || !context->InterruptPhaseEligible)
        return STATUS_SUCCESS;
    if (context->InterruptPhaseComplete) {
        if (context->SuspendedByD0Exit) {
            ULONG rtiStatus = 0;
            ULONG windowMask = 0;
            NTSTATUS presentStatus;
            BOOLEAN coldS4Pending = context->ColdS4ResumePending;

            context->SuspendedByD0Exit = FALSE;
            context->ColdS4ResumePending = FALSE;
            presentStatus = AppleBcmBtVerifyFunctionPresent(
                context, "d0-reentry");
            if (NT_SUCCESS(presentStatus))
                presentStatus = AppleBcmBtEnsureMemoryDecodeEnabled(
                    context, "d0-reentry");
            if (NT_SUCCESS(presentStatus))
                windowMask = AppleBcmBtReadVendorWindowMask(context);
            if (!coldS4Pending && NT_SUCCESS(presentStatus) &&
                windowMask == APPLE_BCM_BT_CONFIG_WINDOW_ALL) {
                context->VendorWindowsProgrammed = TRUE;
                InterlockedExchange(&context->BarGateClosed, 0);
                if (AppleBcmBtBar2Read32(context, APPLE_BCM_BT_BAR2_RTI_STATUS,
                                         &rtiStatus) &&
                    rtiStatus == APPLE_BCM_BT_RTI_STATE_TWO) {
                    context->TransportReady = TRUE;
                    context->PollTimerBackedOff = FALSE;
                    AppleBcmBtStartBthxIo(context);
                    if (context->PollIntervalMs != 0)
                        AppleBcmBtStartPollTimer(context);
                    AppleBcmBtHfpAcxStart(context);
                    BT_LOG(DPFLTR_INFO_LEVEL,
                           "stage=d0-reentry resumed live BCM4388 BT transport "
                           "(rti=%lu)\n",
                           rtiStatus);
                    return STATUS_SUCCESS;
                } else if (rtiStatus == 0 &&
                           NT_SUCCESS(AppleBcmBtColdReattachInPlace(context))) {
                    return STATUS_SUCCESS;
                } else {
                    InterlockedExchange(&context->BarGateClosed, 1);
                    context->VendorWindowsProgrammed = FALSE;
                    BT_LOG(DPFLTR_WARNING_LEVEL,
                           "stage=d0-reentry controller RTI not live after D3 "
                           "(rti=0x%lx); requesting device restart for cold boot\n",
                           rtiStatus);
                    WdfDeviceSetFailed(Device, WdfDeviceFailedAttemptRestart);
                    return STATUS_SUCCESS;
                }
            } else {
                InterlockedExchange(&context->BarGateClosed, 1);
                context->VendorWindowsProgrammed = FALSE;
                if (NT_SUCCESS(presentStatus) &&
                    (coldS4Pending ||
                     windowMask != APPLE_BCM_BT_CONFIG_WINDOW_ALL)) {
                    /*
                     * Cold S4 / D3cold PERST# cleared the Broadcom vendor
                     * config windows (0x70/0x74/0x78/0x80/0x84). Re-attach
                     * in-place on the existing PDO so fn1 does NOT trigger
                     * IRP_MN_SURPRISE_REMOVAL / pci.sys function teardown on
                     * the combo die shared with Wi-Fi fn0 (which otherwise
                     * causes fn0 firmware TRAP 4 ~10 s after S4 wake and
                     * BthMini timeouts). Fall back to WdfDeviceSetFailed only
                     * if in-place cold re-attach fails.
                     */
                    BT_LOG(DPFLTR_INFO_LEVEL,
                           "stage=d0-reentry vendor config windows cleared "
                           "after D3/S4 (mask=0x%02lx/0x%02x); performing "
                           "in-place cold re-attach\n",
                           windowMask, APPLE_BCM_BT_CONFIG_WINDOW_ALL);
                    status = AppleBcmBtColdReattachInPlace(context);
                    if (NT_SUCCESS(status))
                        return STATUS_SUCCESS;
                    context->DartReleaseSafe = TRUE;
                    BT_LOG(DPFLTR_WARNING_LEVEL,
                           "stage=d0-reentry in-place cold re-attach failed "
                           "(0x%x); falling back to device restart\n",
                           status);
                } else {
                    BT_LOG(DPFLTR_WARNING_LEVEL,
                           "stage=d0-reentry function/decode unavailable after D3 "
                           "(0x%x); requesting device restart for cold boot\n",
                           presentStatus);
                }
                WdfDeviceSetFailed(Device, WdfDeviceFailedAttemptRestart);
                return STATUS_SUCCESS;
            }
        }
        /*
         * A D0 exit/entry cycle with no intervening ReleaseHardware. The
         * controller has already been booted and its RTI is in state 2;
         * re-running the boot sequence on a live controller would be worse
         * than declining, and this driver does not claim D3 support.
         */
        BT_LOG(DPFLTR_WARNING_LEVEL, "%s",
              "stage=d0-reentry the interrupt-dependent phase has already run "
              "and is not idempotent, so it is being skipped. This driver does "
              "not support a D3 transition for this function\n");
        return STATUS_SUCCESS;
    }

    status = AppleBcmBtStartInterruptDependentPhase(context);
    context->InterruptPhaseComplete = TRUE;
    if (!NT_SUCCESS(status)) {
        /*
         * NAME THE CALLBACK. A failure here is a POWER IRP failure, and the
         * PnP manager renders it on the devnode as 0xC000009E
         * (STATUS_DEVICE_POWER_FAILURE) -- a status this driver never produces
         * anywhere. On 2026-08-02 that mismatch between the devnode's
         * 0xC000009E and the record's 0xC00000A3 read as a contradiction and
         * cost a diagnosis cycle; both were true, and the outer status was
         * silently naming this callback all along.
         */
        AppleBcmBtTelemetrySetFailPhase(
            &context->Telemetry,
            (uint8_t)AppleBcmBtFailPhaseD0EntryPostInterrupts);
        /*
         * A failed post-interrupts D0 callback is not guaranteed to be
         * followed by ReleaseHardware before PnP retries START. Tear down the
         * DART lease here as well; the phase's deeper failure paths already do
         * this, and the cleanup is deliberately idempotent.
         */
        AppleBcmBtCleanupPhysicalFailure(context);
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=d0-entry status=0x%x the interrupt-dependent phase "
              "failed. PnP will report this on the devnode as 0xC000009E "
              "STATUS_DEVICE_POWER_FAILURE because it is a power IRP; that is "
              "NOT a status this driver produces, and the record's LastStatus "
              "is the real one\n",
              status);
        AppleBcmBtPersistTelemetry(context);
    }

    AppleBcmInterruptDiagSummarize(&context->InterruptFacts,
                                   context->InterruptCount,
                                   "AppleBcmBluetooth");
    return status;
}

NTSTATUS
AppleBcmBtEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context = AppleBcmBtGetContext(Device);

    if (context->SyntheticDevice)
        return STATUS_SUCCESS;

    BT_LOG(DPFLTR_INFO_LEVEL, "stage=d0-exit target=%d closing BAR gate\n",
           (int)TargetState);
    context->TransportReady = FALSE;
    InterlockedExchange(&context->ScoRoutingConfigured, 0);
    if (TargetState == WdfPowerDeviceD3Final)
        AppleBcmBtHfpAcxStop(context);
    else
        AppleBcmBtHfpAcxSuspend(context);
    InterlockedExchange(&context->PollStopping, 1);
    if (context->PollTimer != NULL)
        (VOID)WdfTimerStop(context->PollTimer, TRUE);
    AppleBcmBtStopBthxIo(context);
    InterlockedExchange(&context->BarGateClosed, 1);
    context->VendorWindowsProgrammed = FALSE;
    if (TargetState != WdfPowerDeviceD3Final)
        context->SuspendedByD0Exit = TRUE;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ *
 * Child PDO, DriverEntry, PnP callbacks, IOCTLs
 * ------------------------------------------------------------------ */

/*
 * ------------------------------------------------------------------
 * OPERATOR-OVERRIDABLE BTHX DECLARATIONS
 * ------------------------------------------------------------------
 *
 * WHY THESE EXIST, AND WHY THEY ARE READ HERE RATHER THAN CACHED.
 *
 * MEASURED 2026-08-01: the BTHX handshake completes -- GET_VERSION,
 * SET_VERSION and QUERY_CAPABILITIES all answered STATUS_SUCCESS, zero
 * rejects, version 1 negotiated -- and then BthMini issues nothing further and
 * the child devnode sits at CM_PROB_FAILED_START with problem status
 * 0xC0000182. The step between "capabilities answered" and "first HCI read
 * posted" is BthMini consuming the capabilities, so a value this driver
 * DECLARES was the first-class suspect.
 *
 * IT WAS THE ANSWER. bthmini.sys's Fdo::EvtDevicePrepareHardware validates the
 * BTHX_CAPABILITIES it just read and refuses the transport unless
 * MaxAclTransferInSize >= 259, ScoSupport == ScoSupportHCIBypass and
 * MaxScoChannels == 1; the failure arm is the only STATUS_DEVICE_CONFIGURATION_
 * ERROR in the image. See AppleBcmBluetoothCore.h for the transcription. The
 * compiled-in defaults below now satisfy that rule by construction, and
 * AppleBcmBtRecordCapabilitiesGate evaluates the same rule on every
 * publication so the record names the field rather than implying it.
 *
 * The overrides remain, because a rule read out of one build of one binary is
 * a measurement, not a law, and a measurement that cannot be varied cannot be
 * re-tested. Each is an override in the device hardware key (the INF's .HW
 * section), absent by default so the compiled-in value governs, and each is
 * read on EVERY IOCTL_BTHX_QUERY_CAPABILITIES. That last property is the
 * point: the operator can change one value and restart the CHILD devnode
 * alone, which re-runs the whole BthMini start -- no rebuild, no reboot, and
 * without disturbing a booted controller that took a full bring-up to reach.
 *
 *   BthxMaxAclTransferInSize  REG_DWORD  clamped to
 *                                        [259, min(1028 capacity, 1025 spec)];
 *                                        259 is bthmini's own floor
 *   BthxScoSupport            REG_DWORD  BTHX_SCO_SUPPORT: 0 None,
 *                                        1 HCI, 2 HCIBypass (default -- the
 *                                        only value bthmini accepts)
 *   BthxMaxScoChannels        REG_DWORD  0..255 (default 1 -- the only value
 *                                        bthmini accepts)
 *   BthxIsDeviceIdleCapable   REG_DWORD  0/1
 *   BthxIsDeviceWakeCapable   REG_DWORD  0/1
 *   BthxChildPowerCaps        REG_DWORD  0 = leave the framework's defaults
 *                                        alone, 1 (default) = declare D0-only
 *
 * Whatever was actually published lands in the telemetry record, so a
 * comparison between two boots is a comparison of measurements rather than of
 * recollections.
 */
static ULONG
AppleBcmBtQueryDwordSetting(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                            PCUNICODE_STRING ValueName, ULONG Default)
{
    WDFKEY key;
    ULONG value = 0;
    NTSTATUS status;

    /* PASSIVE_LEVEL only. Every caller is on the parent's BTHX queue, which is
     * WdfExecutionLevelPassive, or in a PnP callback. */
    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
        return Default;
    status = WdfDeviceOpenRegistryKey(Context->Device, PLUGPLAY_REGKEY_DEVICE,
                                      KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return Default;
    status = WdfRegistryQueryULong(key, ValueName, &value);
    WdfRegistryClose(key);
    return NT_SUCCESS(status) ? value : Default;
}

/*
 * RUN THE INBOX STACK'S OWN ACCEPTANCE TEST ON WHAT WE ARE ABOUT TO PUBLISH.
 *
 * This is the difference between a record that describes a declaration and a
 * record that names a defect. bthmini's rule is known exactly (see
 * AppleBcmBluetoothCore.h for the disassembly), so this driver can evaluate it
 * on the same bytes it is about to hand back and say, in the record, which
 * control code and which field the Bluetooth stack is going to reject -- before
 * the stack has rejected it.
 *
 * It deliberately does not CORRECT anything. The declarations are operator
 * overridable so that a hypothesis can be tested; a driver that quietly
 * repaired a deliberate override would make the experiment unfalsifiable and
 * the record a lie. It refuses nothing and returns nothing: its only effect is
 * evidence.
 */
static VOID
AppleBcmBtRecordCapabilitiesGate(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    uint8_t field = AppleBcmBtBthxCapabilitiesGate(
        Context->DeclaredMaxAclTransferInSize, Context->DeclaredScoSupport,
        Context->DeclaredMaxScoChannels);
    uint8_t mask = AppleBcmBtBthxCapabilitiesGateMask(
        Context->DeclaredMaxAclTransferInSize, Context->DeclaredScoSupport,
        Context->DeclaredMaxScoChannels);

    AppleBcmBtTelemetrySetCapabilitiesGate(
        &Context->Telemetry, APPLE_BCM_BT_IOCTL_BTHX_QUERY_CAPABILITIES, field,
        mask);
    if (field == (uint8_t)AppleBcmBtBthxCapsGateOk) {
        BT_LOG(DPFLTR_INFO_LEVEL, "%s",
              "stage=bthx-caps-gate ioctl=0x0041040b verdict=accepted the "
              "capabilities about to be published satisfy bthmini's "
              "Fdo::EvtDevicePrepareHardware test\n");
        return;
    }
    BT_LOG(DPFLTR_ERROR_LEVEL,
          "stage=bthx-caps-gate ioctl=0x0041040b field=%s mask=0x%02x "
          "MaxAclTransferInSize=%lu (needs >= %lu) ScoSupport=%u (needs %u) "
          "MaxScoChannels=%u (needs %u): bthmini will refuse this transport "
          "with STATUS_DEVICE_CONFIGURATION_ERROR and the radio devnode will "
          "sit at CM_PROB_FAILED_START\n",
          AppleBcmBtBthxCapsGateFieldName(field), (ULONG)mask,
          Context->DeclaredMaxAclTransferInSize,
          (ULONG)APPLE_BCM_BT_BTHMINI_MIN_ACL_TRANSFER_IN,
          (ULONG)Context->DeclaredScoSupport,
          (ULONG)APPLE_BCM_BT_BTHMINI_SCO_SUPPORT,
          (ULONG)Context->DeclaredMaxScoChannels,
          (ULONG)APPLE_BCM_BT_BTHMINI_MAX_SCO_CHANNELS);
}

/*
 * Resolves what IOCTL_BTHX_QUERY_CAPABILITIES will publish, and records it.
 * Called from the query handler itself so a child-only devnode restart picks
 * up a changed value.
 */
static VOID
AppleBcmBtQueryDeclaredCapabilities(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    DECLARE_CONST_UNICODE_STRING(aclName, L"BthxMaxAclTransferInSize");
    DECLARE_CONST_UNICODE_STRING(scoName, L"BthxScoSupport");
    DECLARE_CONST_UNICODE_STRING(scoChannelsName, L"BthxMaxScoChannels");
    DECLARE_CONST_UNICODE_STRING(idleName, L"BthxIsDeviceIdleCapable");
    DECLARE_CONST_UNICODE_STRING(wakeName, L"BthxIsDeviceWakeCapable");
    ULONG requestedAcl;
    ULONG sco;
    ULONG scoChannels;
    UCHAR flags = 0;

    requestedAcl = AppleBcmBtQueryDwordSetting(Context, &aclName, 0);
    Context->DeclaredMaxAclTransferInSize =
        AppleBcmBtBthxClampAclTransferInSize(
            requestedAcl, APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE);
    if (requestedAcl != 0 &&
        Context->DeclaredMaxAclTransferInSize == requestedAcl)
        flags |= APPLE_BCM_BT_DECLARED_ACL_OVERRIDDEN;

    /*
     * SCO IS DECLARED AS HCI-BYPASS WITH EXACTLY ONE CHANNEL, AND THAT IS NOT
     * A CAPABILITY CLAIM -- IT IS THE PASSWORD.
     *
     * "Does BthMini refuse a radio that declares no SCO at all?" was the open
     * question this override existed to answer. It is now answered, from the
     * binary rather than from a boot: bthmini.sys 10.0.26100.8972,
     * Fdo::EvtDevicePrepareHardware (RVA 0xe0a0), requires
     * ScoSupport == ScoSupportHCIBypass and MaxScoChannels == 1 and refuses
     * anything else with the single STATUS_DEVICE_CONFIGURATION_ERROR
     * instruction in the whole image -- which is exactly the 0xC0000182 the
     * live J414s reported on 2026-08-01 with ScoSupportNone/0 declared.
     *
     * Nothing is promised by saying so. bthmini's four SCO entry points
     * (BthMini_ScoAddChannel/RemoveChannel/ControlChannel/ValidateChannel,
     * RVAs 0x10d0/0x11b0/0x1140/0x1220) are stubs that trace and return
     * STATUS_NOT_IMPLEMENTED, so no bypass channel can ever be opened against
     * this transport no matter what it declares. Microsoft's own reference
     * transport declares the same pair and its comment on the value is "Only
     * option" (serialhcibus/Fdo.c:481-482).
     *
     * Both stay overridable: they are how a future bthmini that changed its
     * rule would be tested without a rebuild. An override that would fail the
     * gate is NOT refused here -- it is published and recorded, because
     * silently correcting the operator would destroy the experiment. The
     * record says what was published and what bthmini will make of it.
     */
    sco = AppleBcmBtQueryDwordSetting(
        Context, &scoName, (ULONG)APPLE_BCM_BT_BTHMINI_SCO_SUPPORT);
    if (sco > (ULONG)ScoSupportHCIBypass)
        sco = (ULONG)APPLE_BCM_BT_BTHMINI_SCO_SUPPORT;
    Context->DeclaredScoSupport = (UCHAR)sco;

    scoChannels = AppleBcmBtQueryDwordSetting(
        Context, &scoChannelsName,
        (ULONG)APPLE_BCM_BT_BTHMINI_MAX_SCO_CHANNELS);
    Context->DeclaredMaxScoChannels = (UCHAR)(scoChannels > 0xffu ? 0xffu
                                                                  : scoChannels);

    if (AppleBcmBtQueryDwordSetting(Context, &idleName, 0) != 0)
        flags |= APPLE_BCM_BT_DECLARED_IDLE_CAPABLE;
    if (AppleBcmBtQueryDwordSetting(Context, &wakeName, 0) != 0)
        flags |= APPLE_BCM_BT_DECLARED_WAKE_CAPABLE;
    /* Preserve the bit the child's PrepareHardware set; it describes a
     * different decision made on a different device. */
    flags |= (UCHAR)(Context->DeclaredFlags &
                     APPLE_BCM_BT_DECLARED_CHILD_POWER_CAPS);
    Context->DeclaredFlags = flags;

    AppleBcmBtTelemetrySetDeclaredCapabilities(
        &Context->Telemetry, Context->DeclaredMaxAclTransferInSize,
        Context->DeclaredScoSupport, Context->DeclaredMaxScoChannels,
        Context->DeclaredFlags);
    AppleBcmBtRecordCapabilitiesGate(Context);
}

/*
 * The child's power capabilities, and the switch that turns them off.
 *
 * These were introduced in the same change that first got BthMini as far as
 * StartDevice, so they have never been separable from the rest of it. If
 * BthMini wants to power-manage the radio and this PDO says D1/D2 are
 * unsupported, "the transport declared a power contract the stack cannot use"
 * is a candidate explanation for a failed start -- and the only way to
 * distinguish it from the capability values is to be able to NOT declare them.
 * BthxChildPowerCaps=0 leaves the framework's defaults completely alone.
 */
static VOID
AppleBcmBtApplyChildPowerCapabilities(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                                      WDFDEVICE Child)
{
    DECLARE_CONST_UNICODE_STRING(capsName, L"BthxChildPowerCaps");
    WDF_DEVICE_POWER_CAPABILITIES powerCaps;

    if (AppleBcmBtQueryDwordSetting(Context, &capsName, 1) == 0) {
        Context->DeclaredFlags &=
            (UCHAR)~APPLE_BCM_BT_DECLARED_CHILD_POWER_CAPS;
        BT_LOG(DPFLTR_WARNING_LEVEL, "%s",
              "stage=hci-child-pnp BthxChildPowerCaps=0: leaving the "
              "framework's default power capabilities on the child\n");
        return;
    }

    WDF_DEVICE_POWER_CAPABILITIES_INIT(&powerCaps);
    powerCaps.DeviceD1 = WdfFalse;
    powerCaps.DeviceD2 = WdfFalse;
    powerCaps.WakeFromD0 = WdfFalse;
    powerCaps.WakeFromD1 = WdfFalse;
    powerCaps.WakeFromD2 = WdfFalse;
    powerCaps.WakeFromD3 = WdfFalse;
    powerCaps.DeviceState[PowerSystemWorking] = PowerDeviceD0;
    powerCaps.DeviceState[PowerSystemSleeping1] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemSleeping2] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemSleeping3] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemHibernate] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemShutdown] = PowerDeviceD3;
    WdfDeviceSetPowerCapabilities(Child, &powerCaps);
    Context->DeclaredFlags |= APPLE_BCM_BT_DECLARED_CHILD_POWER_CAPS;
}

/*
 * The child devnode's lifecycle marks. Each is a bare interlocked bump: these
 * callbacks exist to be EVIDENCE, and evidence that can itself fail is worth
 * less than no evidence. Nothing here can return an error, so none of them can
 * be the reason a start fails -- which is exactly the property that makes
 * "D0Entry was reached" a usable discriminator.
 */
static VOID
AppleBcmBtMarkChildLifecycle(WDFDEVICE Child, ULONG Bit, volatile LONG *Counter,
                             PCSTR What)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context =
        AppleBcmBtGetContext(WdfPdoGetParent(Child));

    (VOID)InterlockedIncrement(Counter);
    (VOID)InterlockedOr(&context->ChildLifecycleMask, (LONG)Bit);
    BT_LOG(DPFLTR_INFO_LEVEL, "stage=hci-child-pnp %s\n", What);
}

NTSTATUS
AppleBcmBtEvtChildPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw,
                                  WDFCMRESLIST ResourcesTranslated)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context =
        AppleBcmBtGetContext(WdfPdoGetParent(Device));

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    AppleBcmBtMarkChildLifecycle(
        Device, APPLE_BCM_BT_CHILD_LIFECYCLE_PREPARE_HARDWARE,
        &context->ChildPrepareHardwareCount, "PrepareHardware");
    /*
     * Re-apply the child's power capabilities here, not once at creation.
     *
     * This callback runs on EVERY start of the child devnode, so an operator
     * can change the governing registry value and restart the child alone --
     * `pnputil /restart-device` over serial, no rebuild, no reboot, and
     * without disturbing the parent's booted controller. Applying them only in
     * AppleBcmBtCreateChild made the choice reachable exactly once per parent
     * PrepareHardware, which on this machine means once per boot.
     */
    AppleBcmBtApplyChildPowerCapabilities(context, Device);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmBtEvtChildReleaseHardware(WDFDEVICE Device,
                                  WDFCMRESLIST ResourcesTranslated)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context =
        AppleBcmBtGetContext(WdfPdoGetParent(Device));

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    AppleBcmBtMarkChildLifecycle(
        Device, APPLE_BCM_BT_CHILD_LIFECYCLE_RELEASE_HARDWARE,
        &context->ChildReleaseHardwareCount, "ReleaseHardware");
    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmBtEvtChildD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context =
        AppleBcmBtGetContext(WdfPdoGetParent(Device));

    UNREFERENCED_PARAMETER(PreviousState);
    /*
     * THE DISCRIMINATOR. If this is reached, the child's own START succeeded
     * and a CM_PROB_FAILED_START belongs to BthMini, above us. If it is never
     * reached while ChildPdoStep says the PDO was published, the START died at
     * or below this PDO and is ours.
     */
    AppleBcmBtMarkChildLifecycle(Device, APPLE_BCM_BT_CHILD_LIFECYCLE_D0_ENTRY,
                                 &context->ChildD0EntryCount, "D0Entry");
    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmBtEvtChildD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context =
        AppleBcmBtGetContext(WdfPdoGetParent(Device));

    UNREFERENCED_PARAMETER(TargetState);
    AppleBcmBtMarkChildLifecycle(Device, APPLE_BCM_BT_CHILD_LIFECYCLE_D0_EXIT,
                                 &context->ChildD0ExitCount, "D0Exit");
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmBtCreateChild(PAPPLE_BCM_BT_DEVICE_CONTEXT Context)
{
    DECLARE_CONST_UNICODE_STRING(deviceId, L"APPLEBCM\\BCM4388_HCI");
    DECLARE_CONST_UNICODE_STRING(compatibleId, L"MS_BTHX_BTHMINI");
    DECLARE_CONST_UNICODE_STRING(instanceId, L"0");
    DECLARE_CONST_UNICODE_STRING(description, L"Apple BCM4388 Bluetooth HCI");
    DECLARE_CONST_UNICODE_STRING(location, L"Internal PCIe wireless module");
    PWDFDEVICE_INIT childInit;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_PNPPOWER_EVENT_CALLBACKS childCallbacks;
    WDF_DEVICE_PNP_CAPABILITIES pnpCaps;
    WDFDEVICE child = NULL;
    UCHAR step = AppleBcmBtChildStepInitAllocate;
    NTSTATUS status;

    childInit = WdfPdoInitAllocate(Context->Device);
    if (childInit == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Fail;
    }
    WdfDeviceInitSetDeviceType(childInit, FILE_DEVICE_BUS_EXTENDER);
    step = AppleBcmBtChildStepDeviceId;
    status = WdfPdoInitAssignDeviceID(childInit, &deviceId);
    if (!NT_SUCCESS(status))
        goto Fail;
    step = AppleBcmBtChildStepHardwareId;
    status = WdfPdoInitAddHardwareID(childInit, &deviceId);
    if (!NT_SUCCESS(status))
        goto Fail;
    /*
     * MS_BTHX_BTHMINI is the ONLY id that matters to Windows here: bth.inf
     * matches it and installs the BthMini service, which becomes the FDO on
     * this PDO and drives the IOCTL_BTHX_* contract below. The hardware id
     * above is ours and exists so an operator can see which transport this
     * radio came from -- Microsoft's own reference transport does exactly the
     * same thing with SerialBusWdk\UART_H4 (Windows-driver-samples/bluetooth/
     * serialhcibus, WDK/device.h).
     *
     * MEASURED 2026-08-01: bth.inf DID match this PDO on the live J414s
     * (`pnputil /enum-devices /problem` names bth.inf as the driver), so the
     * ids and the Bluetooth setup class are already correct and an INF of our
     * own would change nothing. What failed was one layer further in.
     */
    step = AppleBcmBtChildStepCompatibleId;
    status = WdfPdoInitAddCompatibleID(childInit, &compatibleId);
    if (!NT_SUCCESS(status))
        goto Fail;
    step = AppleBcmBtChildStepInstanceId;
    status = WdfPdoInitAssignInstanceID(childInit, &instanceId);
    if (!NT_SUCCESS(status))
        goto Fail;
    step = AppleBcmBtChildStepDeviceText;
    status = WdfPdoInitAddDeviceText(childInit, &description, &location, 0x409);
    if (!NT_SUCCESS(status))
        goto Fail;
    WdfPdoInitSetDefaultLocale(childInit, 0x409);
    WdfPdoInitAllowForwardingRequestToParent(childInit);
    /*
     * The child's own PnP/power callbacks, matching the four the reference
     * transport registers (serialhcibus/pdo.c:612-619). None of them can fail,
     * because their whole purpose is to record how far the child's START got:
     * a callback that could itself refuse would contaminate the very
     * measurement it exists to produce.
     */
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&childCallbacks);
    childCallbacks.EvtDevicePrepareHardware = AppleBcmBtEvtChildPrepareHardware;
    childCallbacks.EvtDeviceReleaseHardware = AppleBcmBtEvtChildReleaseHardware;
    childCallbacks.EvtDeviceD0Entry = AppleBcmBtEvtChildD0Entry;
    childCallbacks.EvtDeviceD0Exit = AppleBcmBtEvtChildD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(childInit, &childCallbacks);
    step = AppleBcmBtChildStepDeviceCreate;
    status = WdfDeviceCreate(&childInit, WDF_NO_OBJECT_ATTRIBUTES, &child);
    if (!NT_SUCCESS(status))
        goto Fail;
    /* WdfDeviceCreate NULLs childInit on success; nothing below may free it. */

    /*
     * PnP capabilities, stated rather than defaulted. The radio is soldered to
     * the logic board behind a PCIe function, so it is not removable, and a
     * surprise removal costs nothing that is not already lost.
     *
     * The POWER capabilities deliberately do NOT live here any more. They are
     * applied from the child's EvtDevicePrepareHardware, which runs on every
     * child start, so an operator can change BthxChildPowerCaps and restart
     * the child devnode alone rather than the whole parent.
     */
    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);
    pnpCaps.Removable = WdfFalse;
    pnpCaps.SurpriseRemovalOK = WdfTrue;
    pnpCaps.Address = 0;
    pnpCaps.UINumber = 0;
    WdfDeviceSetPnpCapabilities(child, &pnpCaps);

    /*
     * THE QUEUE THAT CARRIES THE TRANSPORT DDI. This is the fix for
     * CM_PROB_FAILED_ADD / 0xC0000010.
     *
     * TWO properties are load-bearing and both are stated in Microsoft's
     * reference transport rather than inferred:
     *
     *   1. EvtIoDeviceControl, not (only) EvtIoInternalDeviceControl.
     *      bthxddi.h's own comment calls IOCTL_BTHX_* "kernel-level (internal)
     *      IOCTLs" and this driver took that literally, registering the
     *      internal handler alone. serialhcibus/pdo.c:750 registers
     *      EvtIoDeviceControl and no internal handler at all, and
     *      serialhcibus/Fdo.c services the five codes from
     *      FdoIoQuDeviceControl. A request type with no dispatch target is
     *      completed by FxPkgIo with STATUS_INVALID_DEVICE_REQUEST BEFORE
     *      dispatch -- which is precisely the 0xC0000010 BthMini's AddDevice
     *      reported. Both are registered here: the internal route costs
     *      nothing, keeps the old behaviour if some build of BthMini really
     *      does use it, and the telemetry record now says which one arrived.
     *
     *   2. PowerManaged = WdfFalse. serialhcibus/pdo.c:743-748: "Cannot be
     *      power managed queue (dispatch only at D0) as BthMini issues BthX
     *      DDI to get version and capabilities before enter D0. A deadlock
     *      occurs if this is power managed." That is also why the failure
     *      appears as a FAILED_ADD rather than a start failure.
     */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                            WdfIoQueueDispatchParallel);
    queueConfig.PowerManaged = WdfFalse;
    queueConfig.EvtIoDeviceControl = AppleBcmBtEvtChildIoctl;
    queueConfig.EvtIoInternalDeviceControl = AppleBcmBtEvtChildInternalIoctl;
    step = AppleBcmBtChildStepQueueCreate;
    status = WdfIoQueueCreate(child, &queueConfig,
                              WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status))
        goto Fail;
    step = AppleBcmBtChildStepAddStaticChild;
    status = WdfFdoAddStaticChild(Context->Device, child);
    if (!NT_SUCCESS(status))
        goto Fail;

    Context->ChildCreated = TRUE;
    AppleBcmBtTelemetrySetChildPdo(&Context->Telemetry,
                                   AppleBcmBtChildStepPublished, STATUS_SUCCESS,
                                   1);
    return STATUS_SUCCESS;

Fail:
    /*
     * Both cleanups used to be missing. WdfDeviceCreate does not free the
     * WDFDEVICE_INIT it failed on, and a child whose queue could not be
     * created was never deleted and never added to the static list, so every
     * failed device restart leaked one WDFDEVICE and one init structure --
     * the same shape of leak as the DART client one fixed in 0.8.0.0.
     */
    if (childInit != NULL)
        WdfDeviceInitFree(childInit);
    if (child != NULL)
        WdfObjectDelete(child);
    AppleBcmBtTelemetrySetChildPdo(&Context->Telemetry, step, (uint32_t)status,
                                   0);
    return status;
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver = NULL;
    NTSTATUS status;

    WDF_DRIVER_CONFIG_INIT(&config, AppleBcmBtEvtDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath,
                             WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmBtHfpAcxDriverInit(driver);
    if (!NT_SUCCESS(status))
        return status;
    /*
     * The earliest moment this driver can leave a mark. WdfGetDriver() is only
     * valid once WdfDriverCreate has succeeded, so this cannot move above the
     * call -- but reaching it at all already proves the INF bound, the service
     * started and the image loaded, which is exactly the fact that a missing
     * StartTelemetry record could not establish on its own.
     */
    AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepDriverEntry, STATUS_SUCCESS);
    return status;
}

/*
 * The periodic completion-ring poll, and the knobs that shape it.
 *
 * Every one is registry-overridable on the DRIVER software key so the fix can
 * be A/B'd offline from the hive without a rebuild -- the repo's standing
 * practice for anything whose value is a hypothesis:
 *
 *   HciPollIntervalMs          REG_DWORD  Default 32, floored at 8, capped
 *                                         at 1000. An EXPLICIT 0 -- formerly
 *                                         "disable the timer" -- is REFUSED
 *                                         since 0.19.0.0 and runs at the
 *                                         default instead; see the measured
 *                                         2026-08-03 failure at the refusal
 *                                         site in AppleBcmBtCreatePollTimer.
 *   HciPollIdleIntervalMs      REG_DWORD  Default 512. 0 means "never demote
 *                                         from HciPollIntervalMs once MSI
 *                                         proves itself" and is still
 *                                         honoured: a faster-than-asked poll
 *                                         only costs wakeups, never replies.
 *   TelemetryPersistIntervalMs REG_DWORD  0 stops the runtime block being
 *                                         re-persisted. Default 1000.
 *                                         Since 0.24.0.0 an EXPLICIT nonzero
 *                                         value also arms fast-persist: the
 *                                         RuntimeDirty gate is bypassed and
 *                                         the record is rewritten every
 *                                         elapsed interval, floored in
 *                                         practice at the poll cadence. Set
 *                                         it to 250 before a diagnostic boot
 *                                         and every capture is at most ~0.3 s
 *                                         stale; leave it absent and the
 *                                         default dirty-gated 1000 ms
 *                                         behaviour is unchanged.
 *
 * FAILING TO CREATE THE TIMER IS NOT FATAL. Without it the rings are still
 * drained by the MSI DPC, by a command's own poll slice and by every
 * IOCTL_BTHX_READ_HCI, which is strictly more than existed before -- so the
 * fail-closed action is to log loudly and continue, not to refuse the start
 * and take the radio away over a diagnostic.
 */
static ULONG
AppleBcmBtReadDriverDword(WDFDEVICE Device, PCUNICODE_STRING Name,
                          ULONG Default, BOOLEAN *Present)
{
    WDFKEY key;
    ULONG value = Default;

    if (Present != NULL)
        *Present = FALSE;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DRIVER,
                                             KEY_READ, WDF_NO_OBJECT_ATTRIBUTES,
                                             &key)))
        return Default;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, Name, &value))) {
        if (Present != NULL)
            *Present = TRUE;
    } else {
        value = Default;
    }
    WdfRegistryClose(key);
    return value;
}

static VOID
AppleBcmBtCreatePollTimer(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                          WDFDEVICE Device)
{
    DECLARE_CONST_UNICODE_STRING(pollName, L"HciPollIntervalMs");
    DECLARE_CONST_UNICODE_STRING(idleName, L"HciPollIdleIntervalMs");
    DECLARE_CONST_UNICODE_STRING(persistName, L"TelemetryPersistIntervalMs");
    WDF_TIMER_CONFIG timerConfig;
    WDF_WORKITEM_CONFIG workItemConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    LARGE_INTEGER frequency;
    BOOLEAN present = FALSE;
    ULONG requested;
    NTSTATUS status;

    /*
     * CAPTURE THE COUNTER FREQUENCY ONCE, HERE, before anything can time
     * anything. Every microsecond figure in the record divides by it, and
     * AppleBcmBtQpcDeltaMicroseconds answers 0 for a zero frequency rather
     * than faulting -- so a missed initialisation would not crash, it would
     * quietly report every latency as zero, which is the worst possible
     * failure for a field whose entire job is to show a latency.
     */
    (VOID)KeQueryPerformanceCounter(&frequency);
    Context->PerformanceFrequency = (ULONGLONG)frequency.QuadPart;

    requested = AppleBcmBtReadDriverDword(
        Device, &pollName, APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS, &present);
    Context->PollIntervalMs =
        AppleBcmBtClampPollIntervalMs(requested, present ? 1 : 0);
    /*
     * AN EXPLICIT HciPollIntervalMs=0 IS NO LONGER HONOURED. MEASURED
     * 2026-08-03 on the live J414s: a stale A/B override of 0 -- set during
     * the 0.16.0.0 latency investigation, and invisible ever since because
     * PLUGPLAY_REGKEY_DRIVER values survive every INF reinstall -- met the
     * 0.18.0.0 write contract and failed the radio POST-START:
     *
     *   Stage=21 TransportReady, every start gate green; InterruptCount=0
     *   (MSI has never delivered on this platform); PollIntervalMs=0,
     *   PollTicks=0; BthMini's three READ_HCIs pended while the ring was
     *   empty, then its first command (HciLastCommandOpcode 0x0c03,
     *   HCI_Reset) was written -- 99 written, 98 completed,
     *   InboundEventsDelivered=0. BthMini Event 3 twice, Event 17 once,
     *   CM_PROB_FAILED_POST_START.
     *
     * The 0-arm was defined as "restore the pre-0.16.0.0 drain topology
     * exactly", and until 0.17.0.0 that was true: WRITE_HCI still drained
     * the reply inside its own synchronous wait. 0.18.0.0 removed that wait
     * (a host command completes when its bytes are accepted), so with the
     * timer disabled and MSI undelivered there is NO remaining drain source
     * after the host's write -- the DPC never fires, the command poll serves
     * only this driver's own bring-up commands, and the read pump drains
     * only at submission, which all happened BEFORE the write. A disabled
     * timer is therefore no longer an A/B arm; it is a deterministic radio
     * failure. The A/B it existed for (the 0.16.0.0 1 ms tick) is closed by
     * the 8 ms floor and the MSI-proven backoff to the idle interval. An
     * operator who wants the slowest supportable poll can ask for 1000.
     */
    if (Context->PollIntervalMs == 0) {
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "HciPollIntervalMs=0 is configured on this devnode and REFUSED: "
              "since the 0.18.0.0 write contract, a disabled poll timer on a "
              "platform without MSI delivery leaves a host command's reply "
              "with no drain source at all, and the 2026-08-03 record shows "
              "exactly that killing the radio post-start (HCI_Reset written, "
              "never delivered, BthMini Event 17). Running at the default "
              "%u ms instead\n",
              APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS);
        Context->PollIntervalMs = APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS;
    }
    present = FALSE;
    requested = AppleBcmBtReadDriverDword(
        Device, &idleName, APPLE_BCM_BT_POLL_IDLE_DEFAULT_MS, &present);
    /*
     * NOT routed through the clamp when ABSENT. AppleBcmBtClampPollIntervalMs
     * answers the ACTIVE default (32) for any absent value -- that is its
     * contract with the active knob -- so passing the idle default through it
     * silently demoted 512 to 32. MEASURED 2026-08-03: the live record read
     * PollIdleIntervalMs=32 with no HciPollIdleIntervalMs anywhere in the
     * hive. Harmless on a boot where MSI never proves itself (the backoff
     * never runs), but on a working-MSI boot it would poll 16x faster than
     * designed, forever, and the record would show a number the source
     * nowhere contains. An explicit 0 stays honoured: "never demote" only
     * ever costs wakeups.
     */
    Context->PollIdleIntervalMs =
        present ? AppleBcmBtClampPollIntervalMs(requested, 1)
                : APPLE_BCM_BT_POLL_IDLE_DEFAULT_MS;
    /*
     * PRESENT vs DEFAULT matters for this knob since 0.24.0.0: an explicit
     * value -- ANY explicit nonzero value, including an explicit 1000 --
     * arms the fast-persist mode that bypasses the RuntimeDirty gate, so a
     * capture can prove its own freshness (see the gate in
     * AppleBcmBtEvtPollTimer). The effective persist floor is the poll
     * cadence itself: the gate runs once per tick, so values below
     * PollIntervalMs behave as PollIntervalMs. An explicit 0 still means
     * "never re-persist", unchanged.
     */
    present = FALSE;
    Context->TelemetryPersistIntervalMs =
        AppleBcmBtReadDriverDword(Device, &persistName, 1000u, &present);
    Context->TelemetryPersistExplicit =
        present && Context->TelemetryPersistIntervalMs != 0;
    BT_LOG(DPFLTR_INFO_LEVEL,
          "stage=device-add poll=%lums poll-idle=%lums persist=%lums "
          "persist-fast=%u\n",
          Context->PollIntervalMs, Context->PollIdleIntervalMs,
          Context->TelemetryPersistIntervalMs,
          (ULONG)Context->TelemetryPersistExplicit);

    /* The work item first: the timer's callback enqueues it, so it must exist
     * before the timer can fire. */
    WDF_WORKITEM_CONFIG_INIT(&workItemConfig, AppleBcmBtEvtPersistWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    status = WdfWorkItemCreate(&workItemConfig, &attributes,
                               &Context->PersistWorkItem);
    if (!NT_SUCCESS(status)) {
        Context->PersistWorkItem = NULL;
        BT_LOG(DPFLTR_WARNING_LEVEL,
              "persist work item creation failed: 0x%x -- the runtime "
              "telemetry block will only be written on the existing "
              "start-path persists\n", status);
    }

    /* One-shot self-rearming timer so MSI backoff (32 ms -> 512 ms) and
     * DisplayOff pause actually change or stop the firing cadence. */
    WDF_TIMER_CONFIG_INIT(&timerConfig, AppleBcmBtEvtPollTimer);
    /* The completion rings must keep being drained while the device is idle;
     * that is the entire point. A power-managed timer would stop exactly when
     * an unsolicited event is most likely to be the thing that wakes it. */
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    attributes.ExecutionLevel = WdfExecutionLevelDispatch;
    status = WdfTimerCreate(&timerConfig, &attributes, &Context->PollTimer);
    if (!NT_SUCCESS(status)) {
        Context->PollTimer = NULL;
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "poll timer creation failed: 0x%x -- unsolicited inbound events "
              "will only be delivered when an MSI arrives, when the host "
              "writes a command, or when the stack posts a read. Pairing will "
              "still work but connect latency will be unbounded\n", status);
    }
}

NTSTATUS
AppleBcmBtEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES queueAttributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_IO_QUEUE_CONFIG manualConfig;
    PAPPLE_BCM_BT_DEVICE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);
    /*
     * Count first, record second: a present DriverEntry step with a zero count
     * is the signature of "PnP never offered this driver a devnode", which is a
     * PCI-enumeration question and not a driver one. Nothing below may run
     * before this pair.
     */
    (VOID)InterlockedIncrement(&AppleBcmBtAddDeviceCount);
    AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepEntered, STATUS_SUCCESS);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleBcmBtEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleBcmBtEvtReleaseHardware;
    /*
     * The firmware boot, the RTI handshake and HCI all wait on the controller,
     * and KMDF has not connected this device's interrupt until it calls this
     * callback. Doing that work in PrepareHardware guaranteed it completed by
     * polling, which is why "no MSI delivery within N ms" appeared on every
     * run whether or not MSI worked.
     */
    callbacks.EvtDeviceD0Entry = AppleBcmBtEvtD0Entry;
    callbacks.EvtDeviceD0EntryPostInterruptsEnabled =
        AppleBcmBtEvtD0EntryPostInterruptsEnabled;
    callbacks.EvtDeviceD0Exit = AppleBcmBtEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);
    /* This FDO owns the HCI PDO. Even on a failed power-up/down, finish the
     * child's teardown before revoking the transport it dispatches through. */
    WdfDeviceInitSetReleaseHardwareOrderOnFailure(
        DeviceInit, WdfReleaseHardwareOrderOnFailureAfterDescendants);

    status = AppleBcmBtHfpAcxDeviceInit(DeviceInit);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepDeviceCreate, status);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
        &attributes, APPLE_BCM_BT_DEVICE_CONTEXT);
    attributes.EvtCleanupCallback = AppleBcmBtEvtDeviceCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepDeviceCreate, status);
        return status;
    }
    context = AppleBcmBtGetContext(device);
    RtlZeroMemory(context, sizeof(*context));
    context->Device = device;
    context->SyntheticDevice = AppleBcmBtIsSyntheticTransport(device);
    context->PhysicalDevice = !context->SyntheticDevice;
    BT_LOG(DPFLTR_INFO_LEVEL, "stage=device-add transport=%s\n",
          context->SyntheticDevice ? "synthetic" : "physical");

    if (!AppleBcmRingInitialize(&context->EventQueue, context->EventQueueStorage,
                                APPLE_BCM_BT_INBOUND_QUEUE_DEPTH,
                                sizeof(context->EventQueueStorage[0])) ||
        !AppleBcmRingInitialize(&context->AclRxQueue, context->AclRxQueueStorage,
                                APPLE_BCM_BT_INBOUND_QUEUE_DEPTH,
                                sizeof(context->AclRxQueueStorage[0]))) {
        BT_LOG(DPFLTR_ERROR_LEVEL, "%s",
              "stage=device-add status=... inbound ring initialization "
              "failed\n");
        AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepInboundRings,
                                      STATUS_UNSUCCESSFUL);
        return STATUS_UNSUCCESSFUL;
    }

    KeInitializeEvent(&context->BootEvent, NotificationEvent, FALSE);
    /* Routed-completion slots. Notification (not synchronization) events so a
     * completion that lands before the waiter reaches KeWaitForSingleObject is
     * still observed rather than consumed by the wait itself. */
    KeInitializeEvent(&context->ControlAckEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&context->CommandEvent, NotificationEvent, FALSE);

    /*
     * THE QUEUE THE HCI CHILD FORWARDS INTO. Three properties, all required:
     *
     *   1. EvtIoDeviceControl as well as EvtIoInternalDeviceControl. The child
     *      forwards with WDF_REQUEST_FORWARD_OPTION_SEND_AND_FORGET, and the
     *      forwarded request keeps its original major function -- so if this
     *      queue has no route for IRP_MJ_DEVICE_CONTROL the request dies here
     *      with the same STATUS_INVALID_DEVICE_REQUEST it used to die with on
     *      the child. Fixing only the PDO would have moved the bug, not
     *      removed it.
     *
     *   2. WdfExecutionLevelPassive. Host WRITE_HCI is enqueue-only, but this
     *      queue also performs pageable bookkeeping and is intentionally kept
     *      at PASSIVE_LEVEL. The driver's private bring-up commands still use
     *      a KEVENT waiter outside the BTHX request path.
     *
     *   3. PowerManaged = WdfFalse, because BthMini issues the version and
     *      capability requests before the child enters D0.
     */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                            WdfIoQueueDispatchSequential);
    queueConfig.PowerManaged = WdfFalse;
    queueConfig.EvtIoDeviceControl = AppleBcmBtEvtIoctl;
    queueConfig.EvtIoInternalDeviceControl = AppleBcmBtEvtInternalIoctl;
    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttributes);
    queueAttributes.ParentObject = device;
    queueAttributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &queueConfig, &queueAttributes,
                              &context->BthxQueue);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepDefaultQueue, status);
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&manualConfig, WdfIoQueueDispatchManual);
    manualConfig.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &manualConfig,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              &context->PendingEventReads);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepPendingEventQueue,
                                      status);
        return status;
    }
    status = WdfIoQueueCreate(device, &manualConfig,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              &context->PendingAclReads);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepPendingAclQueue, status);
        return status;
    }

    status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &context->EventLock);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepEventLock, status);
        return status;
    }
    status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &context->RingLock);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepRingLock, status);
        return status;
    }
    status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES,
                               &context->InterruptLock);
    if (!NT_SUCCESS(status)) {
        AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepInterruptLock, status);
        return status;
    }

    AppleBcmBtCreatePollTimer(context, device);
    status = AppleBcmBtHfpAcxDeviceCreate(context);
    if (!NT_SUCCESS(status)) {
        BT_LOG(DPFLTR_WARNING_LEVEL,
               "stage=device-add HFP ACX device init failed: 0x%x "
               "(Bluetooth radio continues without HFP audio)\n",
               status);
        status = STATUS_SUCCESS;
    }
    AppleBcmBtRecordAddDeviceStep(AppleBcmBtAddStepComplete, status);
    return status;
}

NTSTATUS
AppleBcmBtEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw,
                             WDFCMRESLIST ResourcesTranslated)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context = AppleBcmBtGetContext(Device);
    NTSTATUS status;

    if (context->SyntheticDevice)
        return AppleBcmBtPrepareHardwareSynthetic(context, ResourcesRaw,
                                                   ResourcesTranslated);
    status = AppleBcmBtPrepareHardwarePhysical(context, ResourcesRaw,
                                               ResourcesTranslated);
    if (!NT_SUCCESS(status)) {
        /*
         * NAME THE CALLBACK, at the one place every physical PrepareHardware
         * failure passes through. A failure here surfaces on the devnode as
         * this driver's own status; a failure in the D0-entry power callback
         * surfaces as 0xC000009E instead. Recording which one ran removes the
         * step where an operator has to know that rule to read the record.
         */
        AppleBcmBtTelemetrySetFailPhase(
            &context->Telemetry, (uint8_t)AppleBcmBtFailPhasePrepareHardware);
        AppleBcmBtPersistTelemetry(context);
    } else if (context->DisplayStateHandle == NULL) {
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(Device),
                &kBcmBtGuidConsoleDisplayState,
                AppleBcmBtDisplayStateCallback,
                context,
                &context->DisplayStateHandle))) {
            context->DisplayStateHandle = NULL;
        }
    }
    return status;
}

NTSTATUS
AppleBcmBtEvtReleaseHardware(WDFDEVICE Device,
                             WDFCMRESLIST ResourcesTranslated)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context = AppleBcmBtGetContext(Device);
    BOOLEAN wasTransportReady = context->TransportReady;
    BOOLEAN retainTransport = FALSE;

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    /*
     * STOP THE DRAIN BEFORE THE APERTURES GO. Wait for the callback to finish:
     * it touches BAR0 (the D2H credit doorbell) and the shared DMA region, and
     * tearing either down underneath a running DPC is the kind of race that
     * only ever reproduces on the machine that cannot be debugged.
     */
    context->TransportReady = FALSE;
    InterlockedExchange(&context->ScoRoutingConfigured, 0);
    AppleBcmBtHfpAcxStop(context);
    InterlockedExchange(&context->PollStopping, 1);
    if (context->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(context->DisplayStateHandle);
        context->DisplayStateHandle = NULL;
    }
    AppleBcmBtStopBthxIo(context);
    if (context->PollTimer != NULL)
        (VOID)WdfTimerStop(context->PollTimer, TRUE);
    /* Destroy non-control rings while the retained control ring and BARs are
     * still usable. Only a complete teardown may retain the DART arena. */
    if (context->PhysicalDevice && wasTransportReady &&
        AppleBcmBtDestroyRingsOrderly(context) && context->ArenaReady &&
        context->DartClientAcquired)
        retainTransport = AppleBcmBtRevokeHostWindow(context, FALSE);
    context->ExtendedRingsReady = FALSE;
    /* One last record while the world is still intact, so a session that ends
     * in a surprise removal is not the one session that leaves no evidence. */
    AppleBcmBtPersistTelemetry(context);
    if (retainTransport) {
        context->WarmTransportRetained = TRUE;
        AppleBcmBtReleaseMappedResources(context);
        BT_LOG(DPFLTR_INFO_LEVEL, "%s",
               "stage=teardown retained the DART arena and running RTI "
               "context for the next PrepareHardware on this device object\n");
    } else {
        AppleBcmBtCleanupPhysicalFailure(context);
    }
    /* Persist once more with the teardown outcome. */
    AppleBcmBtPersistTelemetry(context);
    context->InterruptPhaseEligible = FALSE;
    context->InterruptPhaseComplete = FALSE;
    context->Interrupt = NULL;
    return STATUS_SUCCESS;
}

VOID
AppleBcmBtEvtDeviceCleanup(WDFOBJECT Object)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context =
        AppleBcmBtGetContext((WDFDEVICE)Object);

    /* ReleaseHardware revoked the host window before retaining this memory.
     * Object cleanup has no hardware resources, so it only retracts the DART
     * mapping and closes the provider client. */
    AppleBcmBtHfpAcxCleanup(context);
    AppleBcmBtReleaseDartResources(context);
    context->WarmTransportRetained = FALSE;
}

/*
 * APPLE_BCM_BT_TELEMETRY_DDI_MAJOR for the IRP that carried this request.
 *
 * WdfRequestGetType reports the ORIGINAL major function even after
 * WdfRequestForwardToParentDeviceIoQueue has moved the request onto the
 * parent's queue, which is what lets the parent -- the only place with the
 * telemetry record -- answer "internal or not?" for a request the child
 * received.
 */
static UCHAR
AppleBcmBtDdiMajorOf(WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS parameters;

    WDF_REQUEST_PARAMETERS_INIT(&parameters);
    WdfRequestGetParameters(Request, &parameters);
    switch (parameters.Type) {
    case WdfRequestTypeDeviceControl:
        return AppleBcmBtDdiMajorDeviceControl;
    case WdfRequestTypeDeviceControlInternal:
        return AppleBcmBtDdiMajorInternalDeviceControl;
    default:
        return AppleBcmBtDdiMajorNone;
    }
}

/*
 * Records one completed BTHX request and persists the record only when it says
 * something new. HCI traffic is unbounded; a registry write per packet would
 * be its own outage. AppleBcmBtTelemetryNoteTransportDdi returns nonzero for a
 * first sighting of a request kind, the first failure, or a change of major
 * function -- which is exactly the set of facts the next boot needs.
 */
static VOID
AppleBcmBtNoteBthxMajor(PAPPLE_BCM_BT_DEVICE_CONTEXT Context, UCHAR Major,
                        UCHAR RequestKind, NTSTATUS Status)
{
    if (AppleBcmBtTelemetryNoteTransportDdi(&Context->Telemetry, Major,
                                            RequestKind, (uint32_t)Status))
        AppleBcmBtPersistTelemetry(Context);
}

/*
 * NOTE: there is deliberately no AppleBcmBtNoteBthx(Request, ...) convenience
 * wrapper any more. It existed, and its one remaining caller was the child
 * PDO's forward-failure path -- which runs on a DISPATCH-capable queue and
 * must not touch the unlocked record at all. Removing the wrapper makes that a
 * compile-time property rather than a rule someone has to remember: every
 * remaining caller of AppleBcmBtNoteBthxMajor is on the parent's
 * WdfExecutionLevelPassive queue and passes a major function it captured
 * before the request could be completed.
 */

/*
 * An unrecognised control code arriving on the BTHX path.
 *
 * The counters live in the device context as interlocked LONGs rather than in
 * the telemetry record, because this is reachable from the child PDO's queue,
 * which -- matching the reference transport -- is allowed to dispatch at
 * DISPATCH_LEVEL, while the record is an unlocked struct written from the
 * parent's PASSIVE_LEVEL queue. AppleBcmBtPersistTelemetry folds them in on
 * the thread that is about to write the record, so nothing is lost even when
 * the persist attempt below is dropped for being at raised IRQL.
 */
static VOID
AppleBcmBtNoteUnknownDdi(PAPPLE_BCM_BT_DEVICE_CONTEXT Context,
                         ULONG IoControlCode)
{
    LONG previous = InterlockedExchange(&Context->UnknownDdiCodeLast,
                                        (LONG)IoControlCode);
    LONG count = InterlockedIncrement(&Context->UnknownDdiCount);

    if (count == 1)
        (VOID)InterlockedExchange(&Context->UnknownDdiCodeFirst,
                                  (LONG)IoControlCode);

    BT_LOG(DPFLTR_ERROR_LEVEL,
          "stage=bthx-unknown code=0x%08lx the Bluetooth stack issued a "
          "control code this driver does not implement; it was refused with "
          "STATUS_INVALID_PARAMETER. If the radio fails to start, THIS is the "
          "missing piece of the transport contract\n",
          IoControlCode);

    /* Persist only when the code is new, so a retried refusal cannot drive a
     * registry write per attempt. */
    if (count == 1 || previous != (LONG)IoControlCode)
        AppleBcmBtPersistTelemetry(Context);
}

/*
 * The child PDO's whole job on the I/O path: hand the five BTHX codes to the
 * parent, which owns the rings, and refuse everything else. This mirrors
 * serialhcibus/pdo.c's PdoIoQuDeviceControl, including its default of
 * STATUS_INVALID_PARAMETER for an unexpected control code -- deliberately NOT
 * STATUS_INVALID_DEVICE_REQUEST, so a future unexpected refusal can never be
 * confused with the framework's own pre-dispatch rejection, which is the
 * failure this whole change exists to remove.
 *
 * Runs at up to DISPATCH_LEVEL (serialhcibus/pdo.c:1109-1110 says so
 * explicitly), which is why it only forwards: every function that touches the
 * controller waits on an event and must run at PASSIVE_LEVEL, and the parent's
 * queue is configured to guarantee that.
 */
static VOID
AppleBcmBtChildForwardBthx(WDFQUEUE Queue, WDFREQUEST Request,
                           ULONG IoControlCode)
{
    WDF_REQUEST_FORWARD_OPTIONS options;
    WDFDEVICE parent;
    NTSTATUS status;

    parent = WdfPdoGetParent(WdfIoQueueGetDevice(Queue));

    if (AppleBcmBtClassifyBthxControlCode(IoControlCode) ==
        AppleBcmBtBthxRequestUnknown) {
        /*
         * RECORD IT. This used to be a silent STATUS_INVALID_PARAMETER, and
         * that silence is exactly what made the 2026-08-01 start failure
         * unreadable: the record showed three requests, zero rejects, and no
         * HCI -- which is the same record whether BthMini asked for nothing
         * more or asked for something this driver has never heard of. The raw
         * control code is kept verbatim so the answer is "implement 0x00410417"
         * rather than "add more logging".
         */
        AppleBcmBtNoteUnknownDdi(AppleBcmBtGetContext(parent), IoControlCode);
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    WDF_REQUEST_FORWARD_OPTIONS_INIT(&options);
    options.Flags = WDF_REQUEST_FORWARD_OPTION_SEND_AND_FORGET;
    status = WdfRequestForwardToParentDeviceIoQueue(
        Request, WdfDeviceGetDefaultQueue(parent), &options);
    if (!NT_SUCCESS(status)) {
        PAPPLE_BCM_BT_DEVICE_CONTEXT context = AppleBcmBtGetContext(parent);

        /*
         * The parent never sees this request, so the parent's handler cannot
         * record it. Without this the record would show a published child and
         * zero DDI requests -- indistinguishable from "BthMini never spoke to
         * us", which points at a completely different repair.
         *
         * INTERLOCKED, not a direct record write: this queue is
         * DISPATCH-capable (serialhcibus/pdo.c:1109-1110) and
         * Context->Telemetry has no lock. The earlier version of this called
         * AppleBcmBtNoteBthx here, which performed non-atomic read-modify-writes
         * on the shared record from exactly that context -- contradicting the
         * invariant the neighbouring comment claimed.
         */
        (VOID)InterlockedIncrement(&context->ChildForwardFailureCount);
        (VOID)InterlockedExchange(&context->ChildForwardFailureStatus,
                                  (LONG)status);
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=bthx-forward status=0x%x the HCI child could not hand a "
              "BTHX request to the transport; the Bluetooth stack will see a "
              "failure this driver did not intend\n",
              status);
        AppleBcmBtPersistTelemetry(context);
        WdfRequestComplete(Request, status);
    }
}

VOID
AppleBcmBtEvtChildIoctl(WDFQUEUE Queue, WDFREQUEST Request,
                        size_t OutputBufferLength, size_t InputBufferLength,
                        ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    AppleBcmBtChildForwardBthx(Queue, Request, IoControlCode);
}

VOID
AppleBcmBtEvtChildInternalIoctl(WDFQUEUE Queue, WDFREQUEST Request,
                                size_t OutputBufferLength,
                                size_t InputBufferLength, ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    AppleBcmBtChildForwardBthx(Queue, Request, IoControlCode);
}

/*
 * The transport side of the BTHX DDI.
 *
 * Buffer retrieval: IOCTL_BTHX_* are METHOD_NEITHER, and KMDF supports
 * WdfRequestRetrieve{Input,Output}Memory for METHOD_NEITHER only when the
 * request is an internal device control OR came from a kernel-mode driver
 * (learn.microsoft.com, WdfRequestRetrieveInputMemory Remarks). BthMini is a
 * kernel-mode driver, so both routes are covered; a user-mode METHOD_NEITHER
 * caller would be rejected by the framework before reaching here, which is the
 * behaviour this driver wants and the reason it registers no
 * EvtIoInCallerContext callback.
 *
 * Every decision below that is not a WDF call is made by the freestanding,
 * host-tested validators in AppleBcmBluetoothCore.c.
 */
static VOID
AppleBcmBtServiceBthx(WDFQUEUE Queue, WDFREQUEST Request,
                      size_t OutputBufferLength, size_t InputBufferLength,
                      ULONG IoControlCode)
{
    PAPPLE_BCM_BT_DEVICE_CONTEXT context =
        AppleBcmBtGetContext(WdfIoQueueGetDevice(Queue));
    PVOID input = NULL;
    PVOID output = NULL;
    size_t inputSize = 0;
    size_t outputSize = 0;
    UCHAR requestKind = AppleBcmBtClassifyBthxControlCode(IoControlCode);
    /* Captured before anything can complete the request: WdfRequestGetParameters
     * on a completed request is not legal, and the read path below records its
     * outcome only after AppleBcmBtCompleteQueuedRequest has run. */
    UCHAR major = AppleBcmBtDdiMajorOf(Request);
    UCHAR check;
    NTSTATUS status;

    if (InputBufferLength != 0)
    {
        WDFMEMORY memory;
        if (NT_SUCCESS(WdfRequestRetrieveInputMemory(Request, &memory)))
            input = WdfMemoryGetBuffer(memory, &inputSize);
    }
    if (OutputBufferLength != 0)
    {
        WDFMEMORY memory;
        if (NT_SUCCESS(WdfRequestRetrieveOutputMemory(Request, &memory)))
            output = WdfMemoryGetBuffer(memory, &outputSize);
    }

    /*
     * The buffer contract first, on the lengths the I/O manager reported --
     * before any field of the caller's payload is read. A NULL buffer after a
     * non-zero reported length means the retrieval itself failed, which is a
     * transfer-type problem and not a size problem, so it is kept distinct.
     */
    check = AppleBcmBtValidateBthxRequest(requestKind, inputSize, outputSize);
    if (requestKind == AppleBcmBtBthxRequestUnknown) {
        /* Not one of ours. STATUS_INVALID_PARAMETER, matching the sample: the
         * framework's own pre-dispatch refusal is 0xC0000010 and must stay
         * distinguishable from ours. */
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if (check != AppleBcmBtBthxCheckOk) {
        status = check == AppleBcmBtBthxCheckInputTooSmall ||
                         check == AppleBcmBtBthxCheckOutputTooSmall
                     ? STATUS_BUFFER_TOO_SMALL
                     : STATUS_INVALID_PARAMETER;
        goto Complete;
    }

    switch (requestKind) {
    case AppleBcmBtBthxRequestGetVersion:
        if (output == NULL) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        ((PBTHX_VERSION)output)->Version = BTHX_DDI_VERSION_1;
        AppleBcmBtTelemetrySetDdiVersions(&context->Telemetry,
                                          BTHX_DDI_VERSION_1, 0);
        AppleBcmBtNoteBthxMajor(context, major, requestKind, STATUS_SUCCESS);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS,
                                           sizeof(BTHX_VERSION));
        return;

    case AppleBcmBtBthxRequestSetVersion:
        if (input == NULL) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        AppleBcmBtTelemetrySetDdiVersions(
            &context->Telemetry, 0,
            (uint8_t)(((PBTHX_VERSION)input)->Version & 0xffu));
        status = STATUS_SUCCESS;
        break;

    case AppleBcmBtBthxRequestQueryCapabilities: {
        PBTHX_CAPABILITIES capabilities = output;

        if (capabilities == NULL) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        /*
         * Resolve the declarations HERE, on every query, so a changed registry
         * value takes effect on a child-devnode restart alone. This is also
         * the step BthMini stops after on the failing boot, so what we publish
         * is now recorded rather than inferred from the source.
         */
        AppleBcmBtQueryDeclaredCapabilities(context);

        RtlZeroMemory(capabilities, sizeof(*capabilities));
        /*
         * The ACL size includes the 4-byte HCI ACL header (as the reference
         * transport's MAX_HCI_ACLDATA_SIZE does) and is clamped to the smaller
         * of what this transport can deliver and the largest ACL packet that
         * can exist -- and, since 0.11.0.0, to bthmini's own floor of 259 from
         * below. The value it settles on, 1025, was never the reason the
         * 2026-08-01 start failed: bthmini's floor is 259 and 1028 cleared it
         * comfortably. The SCO pair below is what it refused.
         */
        capabilities->MaxAclTransferInSize =
            context->DeclaredMaxAclTransferInSize;
        capabilities->ScoSupport =
            (BTHX_SCO_SUPPORT)context->DeclaredScoSupport;
        capabilities->MaxScoChannels = context->DeclaredMaxScoChannels;
        /* This driver refuses a second D0 entry because the boot sequence is
         * not idempotent; declaring idle/wake capability would invite exactly
         * the transition it cannot perform. Both are overridable, because
         * "does bthport require an idle-capable radio?" is a question this
         * record cannot yet answer. */
        capabilities->IsDeviceIdleCapable =
            (context->DeclaredFlags & APPLE_BCM_BT_DECLARED_IDLE_CAPABLE) != 0;
        capabilities->IsDeviceWakeCapable =
            (context->DeclaredFlags & APPLE_BCM_BT_DECLARED_WAKE_CAPABLE) != 0;
        BT_LOG(DPFLTR_INFO_LEVEL,
              "stage=bthx-caps MaxAclTransferInSize=%lu ScoSupport=%u "
              "MaxScoChannels=%u flags=0x%02x bthmini-verdict=%s\n",
              capabilities->MaxAclTransferInSize,
              (ULONG)capabilities->ScoSupport,
              (ULONG)capabilities->MaxScoChannels,
              (ULONG)context->DeclaredFlags,
              AppleBcmBtBthxCapsGateFieldName(
                  context->Telemetry.TransportDdiCapsGateField));
        AppleBcmBtNoteBthxMajor(context, major, requestKind, STATUS_SUCCESS);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS,
                                           sizeof(*capabilities));
        return;
    }

    case AppleBcmBtBthxRequestWriteHci: {
        PBTHX_HCI_READ_WRITE_CONTEXT hci = input;

        if (hci == NULL || output == NULL) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        check = AppleBcmBtValidateBthxWritePayload(hci->Type, hci->DataLen,
                                                   inputSize);
        if (check != AppleBcmBtBthxCheckOk) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (hci->Type == HciPacketCommand) {
            uint16_t opcode = 0;

            if (!AppleBcmBtValidateHciCommandFrame(hci->Data,
                                                    hci->DataLen)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }

            /*
             * NAME THE COMMAND BEFORE IT IS SENT, NOT AFTER IT FAILS.
             *
             * BthMini's Event ID 3 ("A command sent to the adapter has timed
             * out") names no opcode, so the only place the identity of the
             * hung command exists is here, at the moment it is written. Paired
             * with HciLastCompletedOpcode from the drain, the record answers
             * "which command" on its own.
             */
            if (AppleBcmBtHciCommandOpcode(hci->Data, hci->DataLen, &opcode)) {
                /* BthPort's HCI_Reset clears volatile baseband routing, so
                 * re-apply Broadcom 0xFC1C before the next SCO open. */
                if (opcode == 0x0c03u)
                    InterlockedExchange(&context->ScoRoutingConfigured, 0);
                /* The host-originated SUBSET. HciCommandsWritten counts every
                 * command placed on the ring, including this driver's own, so
                 * that it and HciCommandsCompleted describe one population. */
                (VOID)InterlockedIncrement(&context->HciHostCommandsWritten);
                BT_LOG(DPFLTR_INFO_LEVEL,
                      "stage=hci-write opcode=0x%04x (ogf=%u ocf=0x%03x) "
                      "len=%lu\n",
                      (ULONG)opcode, (ULONG)(opcode >> 10),
                      (ULONG)(opcode & 0x03ffu), hci->DataLen);
            }
            /* Noted BEFORE the write, so a reply that races the doorbell
             * still finds its slot. An accepted command that never gets a
             * reply leaves the slot occupied, which is what
             * HostCommandSlotExhausted is for. */
            AppleBcmBtNoteHostCommandSent(context, opcode);
            AppleBcmBtNoteLeScanCommand(context, opcode, hci->Data,
                                        hci->DataLen);
            {
                const UCHAR *cmdToSend = hci->Data;
                UCHAR cmdCopy[72];

                if (opcode == 0x0406u && hci->DataLen >= 6u) {
                    ULONG dHandle =
                        ((ULONG)hci->Data[3] | ((ULONG)hci->Data[4] << 8)) & 0x0fffu;
                    ULONG dReason = (ULONG)hci->Data[5];
                    (VOID)InterlockedIncrement(&context->HostDiscCount);
                    (VOID)InterlockedExchange(&context->HostLastDiscHandle,
                                              (LONG)dHandle);
                    (VOID)InterlockedExchange(&context->HostLastDiscReason,
                                              (LONG)dReason);
                }

                if (opcode == APPLE_BCM_BT_HCI_OP_SETUP_SYNC_CONN ||
                    opcode == APPLE_BCM_BT_HCI_OP_ACCEPT_SYNC_CONN ||
                    opcode == APPLE_BCM_BT_HCI_OP_ENHANCED_SETUP_SYNC_CONN ||
                    opcode == APPLE_BCM_BT_HCI_OP_ENHANCED_ACCEPT_SYNC_CONN) {
                    ULONG copyLen = hci->DataLen < sizeof(context->ScoLast043d)
                                        ? hci->DataLen
                                        : sizeof(context->ScoLast043d);

                    /* BCM4388 PCIe carries SCO on the HCI/PCIe SCO rings (Data_Path=0x00),
                     * not an external I2S/PCM bus (0x01) that Windows BthPort defaults to
                     * under ScoSupportHCIBypass. Always rewrite Input/Output_Data_Path to
                     * 0x00 (HCI) on a local copy of 0x043D / 0x043E before sending. */
                    if ((opcode == APPLE_BCM_BT_HCI_OP_ENHANCED_SETUP_SYNC_CONN ||
                         opcode == APPLE_BCM_BT_HCI_OP_ENHANCED_ACCEPT_SYNC_CONN) &&
                        hci->DataLen <= sizeof(cmdCopy)) {
                        RtlCopyMemory(cmdCopy, hci->Data, hci->DataLen);
                        (void)AppleBcmBtHciPatchScoSetupDataPath(cmdCopy,
                                                                 hci->DataLen);
                        cmdToSend = cmdCopy;
                    }

                    WdfSpinLockAcquire(context->InterruptLock);
                    RtlCopyMemory(context->ScoLast043d, cmdToSend, copyLen);
                    context->ScoLast043dLen = copyLen;
                    (VOID)InterlockedIncrement(&context->Sco043dCount);
                    (void)AppleBcmBtHciSnoopScoSetupCommand(
                        cmdToSend, hci->DataLen, &context->ScoHostConfig);
                    WdfSpinLockRelease(context->InterruptLock);
                }
                /*
                 * A host command is ALWAYS worth re-persisting. Until 0.24.0.0
                 * only inbound DELIVERY raised the dirty flag, so a click whose
                 * command was written but never answered -- the exact history the
                 * Add-a-device investigation needs to see -- left the record
                 * stale until unrelated traffic happened to dirty it.
                 */
                (VOID)InterlockedExchange(&context->RuntimeDirty, 1);
                status = AppleBcmBtSendHciCommand(context, cmdToSend, hci->DataLen,
                                                  NULL, NULL, FALSE);
            }
            if (!NT_SUCCESS(status)) {
                BT_LOG(DPFLTR_ERROR_LEVEL,
                      "stage=hci-write opcode=0x%04x status=0x%x transport "
                      "did not accept the command\n",
                      (ULONG)opcode, status);
                break;
            }
        } else {
            if (!AppleBcmBtValidateHciAclFrame(hci->Data, hci->DataLen)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            status = AppleBcmBtEnqueueAclFrame(context, hci->Data,
                                               hci->DataLen);
            if (!NT_SUCCESS(status))
                break;
        }
        *(ULONG *)output = AppleBcmBtBthxWriteBytes(hci->DataLen);
        AppleBcmBtNoteBthxMajor(context, major, requestKind, STATUS_SUCCESS);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS,
                                           AppleBcmBtBthxWriteInformation());
        return;
    }

    case AppleBcmBtBthxRequestReadHci: {
        BTHX_HCI_PACKET_TYPE requested;
        APPLE_BCM_RING *ring;
        WDFQUEUE pendingQueue;
        APPLE_BCM_BT_INBOUND_FRAME frame;
        BOOLEAN haveFrame;

        if (input == NULL) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        requested = *(BTHX_HCI_PACKET_TYPE *)input;
        if (AppleBcmBtValidateBthxReadPacketType((uint32_t)requested) !=
            AppleBcmBtBthxCheckOk) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        ring = requested == HciPacketAclData ? &context->AclRxQueue
                                             : &context->EventQueue;
        pendingQueue = requested == HciPacketAclData
                           ? context->PendingAclReads
                           : context->PendingEventReads;

        /*
         * DRAIN FIRST, USING THE STACK'S OWN READ PUMP AS A POLL ENGINE.
         *
         * BthMini keeps a read outstanding at all times, so every completed
         * read is immediately followed by another one arriving here. Draining
         * on the way in therefore bounds an inbound event's delivery latency
         * at ONE READ ROUND TRIP whenever traffic is flowing -- where before
         * 0.16.0.0 the completion rings were only ever drained by the MSI DPC
         * or by the poll slice inside a synchronous command's wait, so an
         * unsolicited event sat in the ring until the host happened to write
         * its next command. The periodic timer covers the idle case; this
         * covers the busy one, and costs five head/tail comparisons.
         */
        AppleBcmBtDrainCompletionRings(context,
                                       AppleBcmBtDrainSourceReadIoctl);

        WdfSpinLockAcquire(context->EventLock);
        haveFrame = FALSE;
        if (AppleBcmRingPeekRead(ring) != NULL) {
            RtlCopyMemory(&frame, AppleBcmRingPeekRead(ring), sizeof(frame));
            AppleBcmRingConsume(ring);
            haveFrame = TRUE;
        }
        WdfSpinLockRelease(context->EventLock);

        if (haveFrame) {
            status = AppleBcmBtCompleteQueuedRequest(Request, &frame,
                                                     requested);
            AppleBcmBtNoteBthxMajor(context, major, requestKind, status);
            return;
        }
        status = WdfRequestForwardToIoQueue(Request, pendingQueue);
        if (NT_SUCCESS(status)) {
            /* Pended, not completed. Counted as accepted: from BthMini's side
             * the read was taken, and the alternative is a record that says a
             * read never happened while one is outstanding. */
            AppleBcmBtNoteBthxMajor(context, major, requestKind,
                                    STATUS_SUCCESS);
            /*
             * ARM, THEN RE-CHECK. There is a window between releasing
             * EventLock above (having found the ring empty) and this request
             * landing on the pending queue, and a frame enqueued by the DPC
             * inside that window sees an empty pending queue and correctly
             * leaves itself in the ring -- where, with no further event to
             * poke the queue, it would sit until the NEXT one arrived. For the
             * last event of a burst, which is exactly what a Command Complete
             * is, "until the next one arrives" means "until BthMini times the
             * command out". Servicing once more here closes the window: either
             * this call finds the frame and completes the request, or the DPC
             * already did and there is nothing to do.
             */
            AppleBcmBtServicePendingQueue(
                context, pendingQueue, ring, context->EventLock, requested,
                &context->HciNoReaderCount,
                requested == HciPacketAclData ? &context->HciAclDropCount
                                              : &context->HciEventDropCount);
            return;
        }
        break;
    }

    default:
        status = STATUS_INVALID_PARAMETER;
        break;
    }

Complete:
    AppleBcmBtNoteBthxMajor(context, major, requestKind, status);
    if (!NT_SUCCESS(status))
        BT_LOG(DPFLTR_ERROR_LEVEL,
              "stage=bthx request=%u status=0x%x the Windows Bluetooth stack "
              "issued a transport-DDI request this driver refused; BthMini "
              "will fail its AddDevice or tear the radio down\n",
              requestKind, status);
    WdfRequestComplete(Request, status);
}

VOID
AppleBcmBtEvtIoctl(WDFQUEUE Queue, WDFREQUEST Request,
                   size_t OutputBufferLength, size_t InputBufferLength,
                   ULONG IoControlCode)
{
    AppleBcmBtServiceBthx(Queue, Request, OutputBufferLength, InputBufferLength,
                          IoControlCode);
}

VOID
AppleBcmBtEvtInternalIoctl(WDFQUEUE Queue, WDFREQUEST Request,
                           size_t OutputBufferLength,
                           size_t InputBufferLength, ULONG IoControlCode)
{
    AppleBcmBtServiceBthx(Queue, Request, OutputBufferLength, InputBufferLength,
                          IoControlCode);
}
