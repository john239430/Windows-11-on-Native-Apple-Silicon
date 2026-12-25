/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_DART_CLIENT_H
#define APPLE_BCM_DART_CLIENT_H

/*
 * Client-side library for the one reconciled DART contract
 * (AppleDartClientAbi.h). Both AppleBcmWifi.sys and AppleBcmBluetooth.sys link
 * this same file; there is no per-driver copy of the transport, which is the
 * structural reason the two designs cannot drift apart again.
 *
 * ---------------------------------------------------------------------------
 * Why these drivers cannot use WDFCOMMONBUFFER / WdfDmaEnabler for real DMA
 * ---------------------------------------------------------------------------
 *
 * Windows has no idea the Apple DART exists. There is no DMAR/IVRS-equivalent
 * table describing it, pci.sys does not know SID 1 exists, and the HAL's DMA
 * subsystem will happily hand back a "logical address" that is simply the
 * physical address. Programming that into the BCM4388 would make the endpoint
 * emit a transaction for an IOVA that has no PTE in the SID-1 domain, which
 * faults in the DART -- the deny-all domain m1n1 installed is doing its job.
 *
 * So the device-visible address must come from the DART provider, and the
 * memory must be described to it by *physical* address:
 *
 *   1. Allocate physically contiguous, 16-KiB-aligned memory below the DART's
 *      42-bit PA ceiling (MmAllocateContiguousMemorySpecifyCacheNode with a
 *      HighestAcceptableAddress that encodes the ceiling, so an out-of-range
 *      allocation is refused at allocation time rather than at MAP time).
 *   2. Ask the provider to map that physical range into this client's IOVA
 *      partition; it writes the PTEs and flushes the SID-1 TLB.
 *   3. Program the returned IOVA into the device.
 *
 * WDFCOMMONBUFFER remains correct for the synthetic/QEMU transport, where
 * there is no DART in the path. That is why both drivers keep it for that path
 * and use this library only for physical hardware.
 *
 * ---------------------------------------------------------------------------
 * One arena per client, sub-allocated in software
 * ---------------------------------------------------------------------------
 *
 * Every MAP costs a SID-1 TLB flush, and a flush is a shared, serializing
 * operation on a domain both radios live in. So each driver maps ONE arena at
 * bring-up and carves its rings, descriptors and packet buffers out of it with
 * AppleBcmDartArenaAlloc, which is pure pointer arithmetic and touches neither
 * the provider nor the TLB. The result is a fixed number of flushes for the
 * whole lifetime of the device and, deliberately, zero page-table activity in
 * the datapath.
 *
 * ---------------------------------------------------------------------------
 * Cache attribute
 * ---------------------------------------------------------------------------
 *
 * T6020's PCIe controller is I/O-coherent: `dma-coherent;` appears in the
 * pcie0 node itself at
 * Linux Asahi arch/arm64/boot/dts/apple/
 * t602x-die0.dtsi:1076 (the node opens at line 1032 and this property precedes
 * the first port00 child). Endpoint DMA therefore snoops the CPU caches and
 * cacheable memory needs no explicit maintenance -- which is exactly why
 * Linux's dma_alloc_coherent returns ordinary cacheable memory for this
 * device. Arenas are MmCached by default for that reason.
 *
 * Ordering still matters and is not provided by coherence: every producer must
 * issue a release barrier before ringing a doorbell and every consumer an
 * acquire barrier after observing an index. Callers use
 * AppleBcmDartArenaWriteBarrier()/ReadBarrier() for that.
 *
 * Because a wrong coherence assumption corrupts data silently rather than
 * failing loudly, the attribute is overridable per driver via the device
 * hardware key's "DmaCached" REG_DWORD (default 1). The value actually used is
 * always logged, so a hardware session that suspects DMA corruption has a
 * one-value experiment available instead of a rebuild.
 */

#include <ntddk.h>
#include <wdf.h>

#include "AppleDartClientAbi.h"
/* For NTASI_APPLE_BCM_MSI_DOORBELL_IOVA: the acquire path is the only place
 * that sees both the DART's mapped doorbell IOVA and the address this build
 * expects the HAL to publish, so it is where the two are compared. */
#include "AppleBcmMsiDiag.h"

#define APPLE_BCM_DART_POOL_TAG 'DmcB' /* "BcmD" */

#define APPLE_BCM_DART_T8020_APCIE0_PA 0x0000000681008000ULL
#define APPLE_BCM_DART_T6000_APCIE0_PA 0x0000000581008000ULL
#define APPLE_BCM_DART_APCIE0_SIZE 0x4000u
#define APPLE_T8103_DART_WIFI_SID 0u
#define APPLE_T6000_DART_WIFI_SID 1u

typedef enum _APPLE_BCM_DART_BYPASS_PTE_FORMAT {
    APPLE_BCM_DART_BYPASS_PTE_T8020 = 0,
    APPLE_BCM_DART_BYPASS_PTE_T6000 = 1,
} APPLE_BCM_DART_BYPASS_PTE_FORMAT;

/*
 * The control code both clients issue, published here rather than hidden in
 * the .c so a caller can persist the value ITS OWN BINARY computes next to the
 * value the provider persists. "server expected X, client sent Y" is then two
 * measurements instead of one measurement and one assumption -- the same
 * discipline AppleDartClientServerCaptureTelemetry() already applies on the
 * provider side.
 */
#define IOCTL_NTASI_DART_CLIENT_REQUEST                                       \
    CTL_CODE(FILE_DEVICE_UNKNOWN, NTASI_DART_CLIENT_IOCTL_FUNCTION,           \
             METHOD_BUFFERED, FILE_ANY_ACCESS)

/* Bounded wait for the provider to publish its interface. AppleDart.sys binds
 * an ACPI node while these drivers bind PCI functions, so PnP gives no
 * ordering guarantee between them and an endpoint can genuinely start first.
 * PrepareHardware runs at PASSIVE_LEVEL on a PnP worker thread, so a bounded
 * wait there is legitimate; an unbounded one never is. */
#define APPLE_BCM_DART_PROVIDER_WAIT_MS 10000u

typedef struct _APPLE_BCM_DART_ARENA {
    PVOID BaseVirtual;     /* MmAllocateContiguous... result (unaligned) */
    SIZE_T RawLength;      /* what was actually allocated */
    PUCHAR AlignedVirtual; /* 16-KiB aligned start of the mapped region */
    uint64_t AlignedPhysical;
    uint64_t Iova;   /* device-visible base, from the provider */
    uint64_t Length; /* mapped length (16-KiB multiple) */
    SIZE_T Offset;   /* sub-allocation bump pointer */
    BOOLEAN Mapped;
    MEMORY_CACHING_TYPE CacheType;
    /* Direct DART mapping state (used when BypassMode is active). */
    PVOID DirectDartMmio;
    PVOID DirectDartPtBase;
    uint32_t DirectDartSid;
    BOOLEAN DirectDartActive;
} APPLE_BCM_DART_ARENA, *PAPPLE_BCM_DART_ARENA;

typedef struct _APPLE_BCM_DART_CLIENT {
    WDFDEVICE Device;
    WDFIOTARGET Target;
    PVOID NotificationHandle;
    KEVENT ProviderArrived;

    BOOLEAN TargetOpen;
    BOOLEAN Acquired;
    BOOLEAN BypassMode;
    /*
     * Set by ClientClose iff the provider CONFIRMED the RELEASE (a reply was
     * received and its core_status was OK). ArenaDestroy's free decision
     * consults this rather than Acquired -- which Close clears whether or not
     * the release round trip worked -- so a Destroy that runs after Close
     * leaks rather than frees when PTE retraction was never confirmed.
     */
    BOOLEAN ReleaseConfirmed;
    uint64_t Token;
    uint32_t Rid;
    uint64_t BypassDartBase;
    uint32_t BypassSid;
    uint32_t BypassPteFormat;

    /* Geometry learned from the provider -- never compiled in. */
    uint64_t PartitionBase;
    uint64_t PartitionLength;
    uint64_t MsiDoorbellIova;
    uint32_t PageShift;
    uint32_t PaWidth;
    uint32_t ProviderSid;

    MEMORY_CACHING_TYPE CacheType;

    /* Diagnostics: what the last refusal actually was, so a caller can log a
     * specific reason rather than a generic NTSTATUS. */
    int LastCoreStatus;
    const char *LastCoreStatusText;

    /*
     * TRANSPORT FORENSICS.
     *
     * An NTSTATUS alone cannot separate "the provider refused me" from "my IRP
     * never reached the provider", and those are opposite bugs with opposite
     * repairs. On 2026-08-01 that ambiguity cost a full offline audit of both
     * sides of the ABI for a Bluetooth acquire that returned 0xC0000010. These
     * fields are set at EVERY exit of the open/acquire path so a caller can
     * persist the answer in its own record and never need the provider's.
     *
     * ReplyReceived is the discriminator that matters most: a provider that
     * refuses ALWAYS answers with a full-size reply and a specific
     * core_status. ReplyReceived == FALSE therefore means the request never
     * got as far as the provider's code, whatever the NTSTATUS says.
     */
    uint32_t IoControlCode;    /* IOCTL_NTASI_DART_CLIENT_REQUEST, as built */
    uint32_t RequestedRid;     /* what the last acquire asked for */
    uint32_t RequestedSid;
    uint8_t LastStep;          /* enum ntasi_dart_client_step */
    BOOLEAN ReplyReceived;     /* a full-size reply came back at all */
    uint32_t ProviderFlags;    /* reply.provider_flags from the last reply */
    NTSTATUS LastTransportStatus; /* NTSTATUS of the last round trip */
} APPLE_BCM_DART_CLIENT, *PAPPLE_BCM_DART_CLIENT;

/*
 * Find and open the provider, waiting up to APPLE_BCM_DART_PROVIDER_WAIT_MS
 * for it to appear if it has not yet. Returns:
 *   STATUS_SUCCESS          -- target open, ready for Acquire
 *   STATUS_DEVICE_NOT_READY -- no provider within the wait window (logged with
 *                              the exact reason: class absent, zero instances,
 *                              or arrival timeout)
 * Any other failure is the underlying WDF error, also logged.
 */
NTSTATUS AppleBcmDartClientOpen(WDFDEVICE Device,
                                PAPPLE_BCM_DART_CLIENT Client,
                                PCSTR LogPrefix);

VOID AppleBcmDartClientSetBypassTarget(PAPPLE_BCM_DART_CLIENT Client,
                                       uint64_t DartBase, uint32_t Sid,
                                       uint32_t PteFormat);

/*
 * Acquire this function's client slot and learn its usable IOVA partition.
 * `Rid` must be the function's PCIe requester ID (0x100 Wi-Fi, 0x101
 * Bluetooth) and `Sid` its DART stream (1 for both -- they share one SID; see
 * the iommu-map-mask 0xff00 fact in drivers/AppleBcmWifi/README.md).
 *
 * Also reads the "DmaCached" override and records the provider's reported
 * page_shift/pa_width, both of which are cross-checked against this build's
 * own constants: a provider that disagrees about the granule or the PA width
 * is refused rather than trusted.
 */
NTSTATUS AppleBcmDartClientAcquire(PAPPLE_BCM_DART_CLIENT Client, uint32_t Rid,
                                   uint32_t Sid, PCSTR LogPrefix);

/*
 * Allocate `Length` bytes of physically contiguous memory (rounded up to the
 * DART granule) and map it into this client's partition. On success the arena
 * is ready for AppleBcmDartArenaAlloc.
 *
 * The returned IOVA is validated with ntasi_dart_client_validate_map_reply()
 * against the partition the provider itself reported, so a provider bug or a
 * forged reply cannot get an out-of-partition IOVA programmed into the device.
 */
NTSTATUS AppleBcmDartArenaCreate(PAPPLE_BCM_DART_CLIENT Client,
                                 PAPPLE_BCM_DART_ARENA Arena, SIZE_T Length,
                                 PCSTR LogPrefix);

/* Unmap and free. Safe on a zeroed/never-created arena.
 *
 * ORDERING CONTRACT: destroy every arena BEFORE AppleBcmDartClientClose.
 * Destroy needs the open, acquired client to send the UNMAP; after Close it
 * can only free when Close's RELEASE was confirmed (Client->ReleaseConfirmed)
 * and otherwise LEAKS the arena -- the fail-safe direction when PTE
 * retraction is unconfirmed. Both drivers order Destroy -> Close today. */
VOID AppleBcmDartArenaDestroy(PAPPLE_BCM_DART_CLIENT Client,
                              PAPPLE_BCM_DART_ARENA Arena, PCSTR LogPrefix);

/*
 * Bump-allocate `Length` bytes with `Alignment` (a power of two) out of the
 * arena, returning both the kernel VA and the device-visible IOVA. Pure
 * arithmetic: no provider round trip, no TLB flush. Returns FALSE if the arena
 * cannot satisfy the request, and never returns a partially-valid pair.
 */
BOOLEAN AppleBcmDartArenaAlloc(PAPPLE_BCM_DART_ARENA Arena, SIZE_T Length,
                               SIZE_T Alignment, PVOID *Virtual,
                               uint64_t *Iova);

/* Reset the bump pointer, invalidating every previous sub-allocation. Used
 * when a bring-up attempt is retried from the top. Zeroes device-visible
 * memory with no barrier of its own: the caller must have quiesced the device
 * first, and must issue its own WriteBarrier before re-ringing any doorbell
 * (current callers do both). */
VOID AppleBcmDartArenaReset(PAPPLE_BCM_DART_ARENA Arena);

/* Release the client slot (which retracts every mapping the provider still
 * holds for it) and close the target. Idempotent. Call only after every
 * arena has been destroyed -- see AppleBcmDartArenaDestroy's ordering
 * contract; an arena destroyed after this close is leaked unless the
 * release was confirmed. */
VOID AppleBcmDartClientClose(PAPPLE_BCM_DART_CLIENT Client, PCSTR LogPrefix);

/* Ordering barriers for the shared-memory protocols. Named rather than
 * open-coded so the intent is reviewable at every call site. */
FORCEINLINE VOID AppleBcmDartArenaWriteBarrier(VOID)
{
    KeMemoryBarrier();
}

FORCEINLINE VOID AppleBcmDartArenaReadBarrier(VOID)
{
    KeMemoryBarrier();
}

#endif
