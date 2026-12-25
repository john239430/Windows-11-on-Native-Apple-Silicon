/* SPDX-License-Identifier: MIT */
#ifndef APPLE_DART_CLIENT_SERVER_H
#define APPLE_DART_CLIENT_SERVER_H

/*
 * AppleDart.sys's side of the one reconciled DART client contract
 * (drivers/AppleBcmCommon/AppleDartClientAbi.h).
 *
 * This is the component that makes AppleDart.sys a *provider* rather than an
 * inventory-only adopter. It is the only code in the tree permitted to:
 *
 *   - write the carveout's client L2 page and the single L1 entry that points
 *     at it (the write path m1n1 reserved for Windows; see
 *     AppleDartClientTableCore.h), and
 *   - write one T8110 register, TLB_CMD at offset 0x80, and only ever with the
 *     SID-1 flush value.
 *
 * Everything else about AppleDart.sys's relationship to the hardware stays
 * exactly as the handoff ABI spec describes: the DART's TCR/TTBR/stream-enable
 * registers are never written, the inherited domain is adopted rather than
 * installed, and every field of the wireless-handoff-ABI-v2 descriptor is
 * validated read-only before any of this becomes reachable.
 *
 * ---------------------------------------------------------------------------
 * Ordering constraint the descriptor CRCs impose
 * ---------------------------------------------------------------------------
 *
 * The handoff descriptor carries a CRC32 of the whole 16-KiB L1 page, and
 * ntasi_dart_runtime_validate_inherited_deny_all() additionally requires the
 * client L2 page to read as all-zero. Both of those become false the moment
 * this module publishes anything. So validation is a strict one-shot gate:
 *
 *   PrepareHardware:  validate descriptor + deny-all shape  (carveout pristine)
 *                     -> only then publish the client L1 entry and allow MAP
 *   ReleaseHardware:  retract every mapping, clear L1[16], flush, and confirm
 *                     the carveout is byte-for-byte pristine again
 *
 * Restoring the pristine state on release is what lets a later
 * PrepareHardware (a D3 cycle, a disable/enable, a driver restart) re-run the
 * same full validation and still pass. A provider that left its entries behind
 * would fail its own CRC check on the second start, which would look like a
 * corrupted handoff rather than the self-inflicted wound it actually is.
 */

#include <ntddk.h>
#include <wdf.h>

#include "../AppleBcmCommon/AppleDartClientAbi.h"
#include "AppleDartClientTableCore.h"
#include "AppleDartWirelessCore.h"

/*
 * Allocation-record capacity. Each MAP consumes one record for as long as it
 * is live. Both endpoint drivers are designed to map a small number of large
 * arenas rather than many small buffers (see AppleBcmDartClient.h), so 32 is
 * generous; the core refuses further reservations with ERR_CAPACITY rather
 * than growing, because no pool allocation may happen on this path.
 */
#define APPLE_DART_CLIENT_MAX_ALLOCATIONS 32u

/*
 * Bounded poll for TLB_CMD.BUSY. m1n1 uses poll32(..., 100) microseconds for
 * the same register (src/dart.c dart_t8110_tlb_invalidate) and Linux uses
 * DART_STREAM_COMMAND_BUSY_TIMEOUT == 100 us with a 1 us step
 * (drivers/iommu/apple-dart.c). This uses the same 1 us step and a 1000-
 * iteration bound: strictly more patient than either primary implementation,
 * while still bounded so a wedged DART cannot hang the calling thread.
 */
#define APPLE_DART_CLIENT_TLB_POLL_ATTEMPTS 1000u
#define APPLE_DART_CLIENT_TLB_POLL_MICROSECONDS 1u

typedef VOID (*APPLE_DART_ENSURE_HARDWARE_READY_FN)(PVOID Context);

typedef struct _APPLE_DART_CLIENT_SERVER {
    WDFDEVICE Device;
    WDFQUEUE Queue;

    /*
     * Serializes every provider operation, and -- as
     * AppleDartWirelessCore.h's synchronization contract requires -- is also
     * held across the page-table writes and the TLB flush those operations
     * report as completed. A wait lock (not a spin lock) because the flush
     * poll and the queue's own dispatch both run at PASSIVE_LEVEL.
     */
    WDFWAITLOCK Lock;

    /* Live only between a successful PrepareHardware and ReleaseHardware. */
    volatile ULONG *DartRegisters; /* for the single TLB_CMD write */
    ULONG DartRegisterLength;
    uint64_t *L1;                  /* carveout + 0x0000 */
    uint64_t *ClientL2;            /* carveout + 0x8000 */
    uint64_t ClientL2Physical;
    uint64_t ExpectedL1Entry;
    APPLE_DART_ENSURE_HARDWARE_READY_FN EnsureHardwareReady;
    PVOID HardwareContext;

    struct ntasi_dart_wireless_core Core;
    struct ntasi_dart_wireless_allocation_storage
        Allocations[APPLE_DART_CLIENT_MAX_ALLOCATIONS];
    uint8_t PageBitmap[NTASI_DART_WIRELESS_PAGE_BITMAP_BYTES];

    /*
     * Per-client bookkeeping the wire protocol needs but the portable core
     * does not model: the allocation handles a client currently owns, so
     * RELEASE (or a surprise client teardown) can retract them all instead of
     * stranding IOVA in the shared domain forever.
     */
    struct {
        struct ntasi_dart_wireless_client_token Token;
        BOOLEAN Acquired;
        uint32_t Rid;
        uint64_t PartitionBase;
        uint64_t PartitionLength;
        struct ntasi_dart_wireless_allocation_handle
            Handles[APPLE_DART_CLIENT_MAX_ALLOCATIONS];
        uint64_t HandleIova[APPLE_DART_CLIENT_MAX_ALLOCATIONS];
        uint64_t HandleLength[APPLE_DART_CLIENT_MAX_ALLOCATIONS];
        BOOLEAN HandleColdCleared[APPLE_DART_CLIENT_MAX_ALLOCATIONS];
        ULONG HandleCount;
    } Clients[2];

    BOOLEAN Ready;            /* domain adopted, MAP permitted */
    BOOLEAN ClientL1Installed;
    BOOLEAN InterfacePublished;
    /*
     * Whether WdfDeviceConfigureRequestDispatching() actually accepted this
     * queue as the destination for IRP_MJ_INTERNAL_DEVICE_CONTROL, and the
     * NTSTATUS it returned. FALSE here means no client request can ever reach
     * AppleDartClientEvtInternalIoctl: WDF completes them all with
     * STATUS_INVALID_DEVICE_REQUEST before dispatch, while the devnode still
     * reports itself healthy. Both are snapshotted into the REG_BINARY record
     * so that state is readable offline instead of inferred from
     * IoctlEntries == 0 -- which is also what a provider nobody has called yet
     * looks like.
     *
     * Set once, in AppleDartClientServerCreate(); AppleDartClientServerStart()
     * must never touch them, because the route is a property of the device's
     * WDF configuration and not of the current hardware session.
     */
    BOOLEAN InternalIoctlDispatchConfigured;
    NTSTATUS InternalIoctlDispatchStatus;
    ULONG MapCount;
    ULONG UnmapCount;
    ULONG FlushCount;
    ULONG RejectCount;

    /*
     * Desktop-readable transport forensics. These exist because RejectCount
     * alone cannot answer the question that actually matters when a client
     * gets STATUS_INVALID_DEVICE_REQUEST: was the request refused HERE, or did
     * it never arrive?
     *
     * IoctlEntries counts entries into AppleDartClientEvtInternalIoctl before
     * any test is applied, so `IoctlEntries == 0` while a client reports
     * 0xC0000010 is positive proof the IRP was completed by the framework
     * without ever reaching this driver's code -- a routing problem, not a
     * protocol one. They are snapshotted into the REG_BINARY start-telemetry
     * record by AppleDartClientServerCaptureTelemetry().
     *
     * Deliberately NOT inside Clients[]: AppleDartClientServerStart() zeroes
     * that array on every (re)start, and the whole value of these counters is
     * that they survive a restart.
     */
    ULONG IoctlEntries;
    ULONG LastIoControlCode;
    ULONG LastOpcode;
    /*
     * Per-RID ACQUIRE outcomes, indexed the same way Clients[] is. Kept
     * separate from Clients[] for the reason above: an acquire that FAILED
     * leaves no client slot behind to inspect, which is exactly the case being
     * diagnosed.
     */
    struct {
        uint32_t Rid;
        int32_t LastStatus;
        ULONG Attempts;
    } AcquireOutcome[2];
    /*
     * Bumped whenever one of the fields above changes in a way a human would
     * want to see. The publisher compares it against the generation it last
     * wrote, so the registry is touched on real events only and never on the
     * MAP/UNMAP fast path.
     */
    ULONG TelemetryGeneration;
    ULONG PublishedTelemetryGeneration;
} APPLE_DART_CLIENT_SERVER, *PAPPLE_DART_CLIENT_SERVER;

/*
 * Snapshot the transport counters into a start-telemetry record. Pure copy: it
 * takes no lock, touches no hardware, and cannot fail, so it is safe to call
 * from the publish path regardless of what the caller already holds.
 */
struct apple_dart_start_telemetry_v1;
VOID AppleDartClientServerCaptureTelemetry(
    const APPLE_DART_CLIENT_SERVER *Server,
    struct apple_dart_start_telemetry_v1 *Telemetry);

/*
 * Create the IOCTL queue and publish the device interface. Called once from
 * EvtDeviceAdd, i.e. before any resource is known: the interface exists but
 * every request is refused with NTASI_DART_CLIENT_ERR_NOT_READY until
 * AppleDartClientServerStart() runs. Publishing early is deliberate -- it lets
 * an endpoint driver that started first find the interface and wait on it,
 * rather than having to poll for its arrival.
 */
NTSTATUS AppleDartClientServerCreate(PAPPLE_DART_CLIENT_SERVER Server,
                                     WDFDEVICE Device);

/*
 * Arm the provider. Must be called from EvtDevicePrepareHardware only after
 * the wireless-handoff descriptor and the inherited deny-all table shape have
 * both validated, and only while the carveout is still pristine.
 *
 * `DartRegisters` must be a writable mapping of the T8110 aperture;
 * `CarveoutBase` the writable mapping of the 64-KiB page-table carveout;
 * `CarveoutPhysical` its ACPI-discovered physical base (never a constant).
 *
 * Installs L1[16] -> the client L2 table and flushes SID 1 once, so that the
 * table pointer is live before any client can ask for a mapping. The client L2
 * itself stays all-zero, so this changes nothing that is reachable by DMA: it
 * adds a path to 2048 invalid entries.
 */
NTSTATUS AppleDartClientServerStart(PAPPLE_DART_CLIENT_SERVER Server,
                                    volatile ULONG *DartRegisters,
                                    ULONG DartRegisterLength,
                                    PUCHAR CarveoutBase,
                                    ULONG CarveoutLength,
                                    uint64_t CarveoutPhysical);

/*
 * Retract everything and restore the carveout to its pristine handoff state.
 * Safe to call when never started. Returns STATUS_SUCCESS only if the client
 * L2 page and L1[16] really did end up zero again; a non-success return means
 * the domain is NOT in the state a subsequent PrepareHardware will accept, and
 * is logged with the exact reason.
 */
NTSTATUS AppleDartClientServerStop(PAPPLE_DART_CLIENT_SERVER Server);

/*
 * Register the device-level DART hardware register restore callback so both
 * EvtDeviceD0Entry and an early wireless client IOCTL (sibling ACPI/PCIe
 * resume race) can restore TTBR/TCR + L1[16] atomically under Server->Lock.
 */
VOID AppleDartClientServerSetHardwareRestoreCallback(
    PAPPLE_DART_CLIENT_SERVER Server,
    APPLE_DART_ENSURE_HARDWARE_READY_FN Callback,
    PVOID Context);

/*
 * Re-install L1[16] -> ClientL2 after a cold S4 boot where the firmware
 * re-initialized the EfiReservedMemoryType page-table carveout to deny-all.
 * Warm S0ix leaves L1[16] intact and performs zero writes.
 */
NTSTATUS AppleDartClientServerRestoreL1(PAPPLE_DART_CLIENT_SERVER Server);

#endif
