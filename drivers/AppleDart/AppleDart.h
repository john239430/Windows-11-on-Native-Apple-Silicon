/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleDartAcpiDiscoveryCore.h"
#include "AppleDartCore.h"
#include "AppleDartRuntimeCore.h"
#include "AppleDartT8110DomainCore.h"
#include "AppleDartTelemetry.h"
#include "AppleDartWirelessHandoffCore.h"

/*
 * The client-provider component. AppleDartClientServer.h deliberately does not
 * include this header (it takes the carveout base/length/physical as
 * parameters rather than reaching for the APPLE_DART_J414S_PT_* macros), so
 * this include direction is the acyclic one.
 */
#include "AppleDartClientServer.h"

/*
 * The T8110 register aperture is a fixed silicon location on every J414s: it
 * is legitimate to match it by exact physical address.
 */
#define APPLE_DART_J414S_PCIE0_BASE 0x0000000594000000ULL
#define APPLE_DART_J414S_PCIE0_LENGTH 0x00004000UL

/*
 * The 64-KiB page-table carveout is NOT a fixed silicon location: m1n1
 * dynamically allocates it from the top of memory
 * (src/wireless_handoff.c, top_of_memory_alloc()), so its physical base
 * varies with installed RAM and boot_args layout. AppleDart.sys therefore
 * DISCOVERS this resource by size/alignment only -- never by comparing its
 * base against a hardcoded constant -- and then validates the self-
 * describing wireless-handoff-ABI-v2 descriptor m1n1 writes into its last
 * 16-KiB page (AppleDartWirelessHandoffCore.h) before trusting anything
 * about its contents. See
 * drivers/AppleDart/DART_HANDOFF.md for the full contract.
 *
 * A driver used to hardcode this base
 * (APPLE_DART_J414S_PT_CARVEOUT_BASE = 0x10022000000); that was the ABI
 * mismatch this module now closes. Do not reintroduce a fixed base here.
 */
#define APPLE_DART_J414S_PT_CARVEOUT_LENGTH 0x00010000UL
#define APPLE_DART_J414S_PT_L1_OFFSET 0x0000UL
#define APPLE_DART_J414S_PT_MSI_L2_OFFSET 0x4000UL
#define APPLE_DART_J414S_PT_CLIENT_L2_OFFSET 0x8000UL
#define APPLE_DART_J414S_PT_DESCRIPTOR_OFFSET 0xc000UL

/*
 * The DRT0 integer-method channel, i.e. how this driver learns both physical
 * ranges now that DRT0 publishes no _CRS for them. See
 * AppleDartAcpiDiscoveryCore.h for why the channel is methods rather than
 * resources, and why each 64-bit value has a "high half" companion.
 *
 * Every name is exactly four characters, because ACPI name segments are and
 * because ACPI_EVAL_INPUT_BUFFER's MethodName field is UCHAR[4] with no
 * terminator.
 *
 *   DRTB / DRTH  the T8110 register aperture base, and its bits 63:32
 *   DRTL         the aperture length
 *   RSVB / RSVH  this boot's m1n1 page-table reservation base, and its bits
 *                63:32
 *   RSVS         the reservation size
 *
 * DRTH and RSVH are OPTIONAL: a firmware image that predates them still
 * starts this driver, provided its ACPI implementation returns 64-bit method
 * results intact. If it does not, the driver says so by name instead of
 * failing generically.
 */
#define APPLE_DART_ACPI_METHOD_DART_BASE "DRTB"
#define APPLE_DART_ACPI_METHOD_DART_BASE_HIGH "DRTH"
#define APPLE_DART_ACPI_METHOD_DART_LENGTH "DRTL"
#define APPLE_DART_ACPI_METHOD_RESERVATION_BASE "RSVB"
#define APPLE_DART_ACPI_METHOD_RESERVATION_BASE_HIGH "RSVH"
#define APPLE_DART_ACPI_METHOD_RESERVATION_SIZE "RSVS"

/*
 * An ACPI method reply holding one integer needs 12 (ACPI_EVAL_OUTPUT_BUFFER
 * header) + 8 (ACPI_METHOD_ARGUMENT_V2 header) + 8 (the widest integer) = 28
 * bytes. The buffer is deliberately far larger so that a firmware returning
 * something unexpected produces a decode rejection with a specific status
 * rather than a truncated transfer that is harder to diagnose.
 */
#define APPLE_DART_ACPI_REPLY_BYTES 128u

/* An ACPI evaluation must never be able to wedge device start. */
#define APPLE_DART_ACPI_EVAL_TIMEOUT_SECONDS 5

#define APPLE_DART_TAG 'traD'

/*
 * Generic MMIO window bookkeeping, same shape as AppleSpi3Diag's
 * APPLE_SPI3_MMIO_CONTEXT: a mapped base/length pair for one register
 * region reported by ACPI.
 */
typedef struct _APPLE_DART_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
    PHYSICAL_ADDRESS PhysicalBase;
} APPLE_DART_MMIO_CONTEXT, *PAPPLE_DART_MMIO_CONTEXT;

typedef struct _APPLE_DART_DEVICE_CONTEXT {
    WDFDEVICE Device;

    /* One DART IOMMU instance's register window. */
    APPLE_DART_MMIO_CONTEXT Dart;
    APPLE_DART_MMIO_CONTEXT PageTables;

    ULONG InterruptResourceCount;
    ULONG MemoryResourceCount;

    /*
     * The composed, validated DRT0 method plan: the two TRUE physical ranges
     * this driver maps. Populated by PrepareHardware before either
     * MmMapIoSpaceEx call; Dart.PhysicalBase/PageTables.PhysicalBase are then
     * exactly AcpiPlan.dart_base/AcpiPlan.reservation_base, which is what
     * keeps every physical-equality check in the wireless-handoff ABI v2
     * validation meaningful.
     */
    struct ntasi_dart_acpi_plan AcpiPlan;

    /*
     * Which IOCTL_ACPI_EVAL_METHOD generation this machine's acpi.sys
     * accepted (NTASI_DART_ACPI_EVAL_V2 or _V1), and whether the firmware
     * published the optional high-half methods. Recorded because the pair
     * "V1 only" plus "no high-half methods" is precisely the combination that
     * cannot represent a J414s reservation address, and a log reader should
     * not have to infer it.
     */
    ULONG AcpiEvalVersion;
    BOOLEAN AcpiHighHalvesPublished;
    BOOLEAN AcpiValueWasReconstructed;

    /*
     * Set when DRT0 also published the register aperture as an arbitrable
     * _CRS memory resource. Zero for the firmware this driver was written
     * against; supported so that restoring an aperture-only _CRS later is a
     * firmware-only change.
     */
    BOOLEAN CrsApertureSeen;

    /*
     * This ACPI instance is the source-pinned T6020 port-0 T8110 DART.  Other
     * DART and SART instances require their own hardware IDs and drivers;
     * they must never be inferred from resource ordering here.
     */
    const struct ntasi_dart_params *DartParams;
    struct ntasi_dart_t8110_domain_snapshot InheritedDomain;

    /*
     * The validated wireless-handoff-ABI-v2 descriptor discovered inside
     * PageTables. Populated only once ntasi_dart_wireless_handoff_validate()
     * has returned OK; PageTables.PhysicalBase (not a hardcoded constant) is
     * the carveout's discovered physical base, and
     * WirelessHandoffDescriptor.l1_physical/msi_l2_physical equal it plus
     * the fixed ABI offsets.
     */
    struct ntasi_dart_wireless_handoff_descriptor WirelessHandoffDescriptor;

    BOOLEAN InventoryReady;
    BOOLEAN InheritedDomainReady;
    BOOLEAN WirelessHandoffReady;
    BOOLEAN HardwareReady;

    /*
     * The DART client provider. Armed only after every read-only validation
     * above has passed, and only while the carveout is still byte-for-byte as
     * m1n1 published it. See AppleDartClientServer.h for why that ordering is
     * mandatory (the handoff descriptor CRCs cover the L1 page this provider
     * then writes one entry of).
     */
    APPLE_DART_CLIENT_SERVER ClientServer;

    /*
     * Offline start telemetry. Written to this driver's own software key at
     * every stage transition and flushed once at the end of PrepareHardware,
     * so the reason a start failed survives the boot and is readable from the
     * SSD on the build host -- see AppleDartTelemetry.h for why the devnode's
     * single 0xC0000182 is not enough to identify any of the nine refusal
     * sites.
     */
    struct apple_dart_start_telemetry_v1 StartTelemetry;
} APPLE_DART_DEVICE_CONTEXT, *PAPPLE_DART_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_DART_DEVICE_CONTEXT, AppleDartGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleDartEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleDartEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleDartEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY         AppleDartEvtD0Entry;

/*
 * Write the REG_BINARY start-telemetry record under PLUGPLAY_REGKEY_DRIVER.
 *
 * Exported (rather than static, as it was through version 1) so the client
 * provider can refresh the record when a transport event changes it -- an
 * acquire, a release, or a rejected control code, all of which happen long
 * after PrepareHardware has returned. Every failure inside is logged and
 * swallowed: this function cannot fail its caller and must never be given a
 * way to. PASSIVE_LEVEL only.
 */
VOID AppleDartPublishTelemetry(PAPPLE_DART_DEVICE_CONTEXT Context,
                               BOOLEAN Flush);
