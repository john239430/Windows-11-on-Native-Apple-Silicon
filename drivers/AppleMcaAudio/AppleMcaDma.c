/* SPDX-License-Identifier: MIT */
/*
 * AppleMcaAudio DMA layer: the SIO DART stream the ADMAC lives behind, the
 * contiguous arena its rings are carved from, and the polled start/stop/drain
 * of one capture channel.
 *
 * All the arithmetic is in AppleMcaDmaCore (the ring) and AppleMcaCaptureCore
 * (the register plans), both host-tested.  This file owns the ordering, the
 * MMIO and the memory, which is the part that cannot be host-tested.
 *
 * ==========================================================================
 *                    WHY THIS FILE REFUSES DART BYPASS
 * ==========================================================================
 * The audio ADMAC has `iommus = <&sio_dart 2>`: every address in a descriptor
 * is a SID-2 IOVA.  There are two ways to make that work.
 *
 *   (a) Put SID 2 in bypass and hand ADMAC physical addresses.  Two register
 *       writes, no page tables, and a bus master that can write to every byte
 *       of the machine's RAM for as long as the driver is loaded.
 *   (b) Install a translating domain that maps exactly the capture arena.
 *       Then a descriptor built from a wrong address takes a DART fault
 *       instead of quietly corrupting somebody else's memory.
 *
 * This driver does (b), and does not fall back to (a) on failure -- it just
 * does not capture.  The project already has one subsystem whose DARTs are in
 * bypass and it is recorded as a standing hazard; adding a second one to save
 * fifty lines would be a bad trade in a driver whose whole purpose is to keep
 * an unprotected amplifier array safe.
 *
 * ==========================================================================
 *                              COHERENCY
 * ==========================================================================
 * The arena is mapped MmCached and the DART tables live in it.  That is only
 * correct if ADMAC's reads and writes are coherent with the CPU caches, which
 * is what the device's ACPI _CCA = One asserts and what every Apple-silicon
 * SoC master this project has touched does in practice.  It is nonetheless an
 * ASSUMPTION, and the failure mode is a thermal model reading stale sense
 * data, so a KeMemoryBarrier() brackets every table publish and every
 * descriptor push; if a first boot shows stale data the fix is a non-cached
 * arena, not a longer poll.
 */

#include "AppleMcaAudio.h"
#include "AppleMcaSpeakerSafety.h"

/* ------------------------------------------------------------- helpers -- */

static ULONG64 AppleMcaAlignUp64(ULONG64 value, ULONG64 alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

/* T8103 (dart,t8020) SIO DART registers (0x235004000, SID 2 = ADMAC). */
#define NTASI_DART_T8020_TLB_OP            0x0020u
#define NTASI_DART_T8020_TLB_OP_FLUSH      (1u << 20)
#define NTASI_DART_T8020_TLB_OP_BUSY       (1u << 2)
#define NTASI_DART_T8020_TLB_OP_SIDMASK    0x0034u
#define NTASI_DART_T8020_CONFIG            0x0060u
#define NTASI_DART_T8020_CONFIG_LOCK       (1u << 15)
#define NTASI_DART_T8020_ENABLED_STREAMS   0x00FCu
#define NTASI_DART_T8020_TCR(sid)          (0x0100u + 4u * (sid))
#define NTASI_DART_T8020_TCR_TRANSLATE     (1u << 7)
#define NTASI_DART_T8020_TTBR(sid)         (0x0200u + 16u * (sid))
#define NTASI_DART_T8020_TTBR_VALID        (1u << 31)
#define NTASI_DART_T8020_L1_VALID          0x1ull
#define NTASI_DART_T8020_L2_FLAGS          ((0xFFFull << 40) | 0x3ull)

static NTSTATUS AppleMcaDartPollT8020(PVOID Dart)
{
    ULONG attempts;

    for (attempts = 0; attempts < 1000u; attempts++) {
        if ((AppleMcaRead32(Dart, NTASI_DART_T8020_TLB_OP) &
             NTASI_DART_T8020_TLB_OP_BUSY) == 0u) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS AppleMcaDartPoll(PVOID Dart)
{
    ULONG attempts;

    for (attempts = 0; attempts < 1000u; attempts++) {
        ULONG value = AppleMcaRead32(Dart, NTASI_MCA_DART_TLB_COMMAND_OFFSET);

        if ((value & NTASI_MCA_DART_TLB_COMMAND_BUSY) == 0u) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_IO_TIMEOUT;
}

static PVOID AppleMcaT6000DartBank(PNTASI_MCA_ADAPTER Adapter, ULONG Bank);
static NTSTATUS AppleMcaT6000DartFlush(PVOID Dart);

static NTSTATUS AppleMcaDartFlush(PNTASI_MCA_ADAPTER Adapter)
{
    PVOID dart = Adapter->Mapped[NTASI_MCA_RES_SIO_DART];
    NTSTATUS status;

    if (dart == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (Adapter->IsT8103) {
        AppleMcaWrite32(dart, NTASI_DART_T8020_TLB_OP_SIDMASK,
                        1u << NTASI_MCA_DART_SID_ADMAC);
        AppleMcaWrite32(dart, NTASI_DART_T8020_TLB_OP, NTASI_DART_T8020_TLB_OP_FLUSH);
        return AppleMcaDartPollT8020(dart);
    }

    if (Adapter->J316s) {
        ULONG bank;

        for (bank = 0; bank < NTASI_MCA_J316S_DART_BANKS; bank++) {
            status = AppleMcaT6000DartFlush(AppleMcaT6000DartBank(Adapter, bank));
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
        return STATUS_SUCCESS;
    }

    status = AppleMcaDartPoll(dart);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    AppleMcaWrite32(dart, NTASI_MCA_DART_TLB_COMMAND_OFFSET,
                    ntasi_mca_dart_tlb_flush_value(NTASI_MCA_DART_SID_ADMAC));
    return AppleMcaDartPoll(dart);
}

/* --------------------------------------------------------- the arena ---- */

/*
 * Layout, all 16-KiB aligned because that is the DART's page size:
 *
 *   +0x0000  L1 table          (one 16-KiB page, 2048 entries)
 *   +0x4000  L2 table          (one 16-KiB page, covering 32 MiB of IOVA)
 *   +0x8000  sense ring buffer (periods * 4096 frames * 24 bytes)
 *   +.....   microphone ring buffer
 *
 * Only the ring buffers are mapped into the DART; the tables themselves are
 * reached by physical address through TTBR and must never be reachable by the
 * device.
 */
#define NTASI_MCA_ARENA_TABLE_BYTES (2u * (ULONG)NTASI_MCA_DART_PAGE_SIZE)

/*
 * The arena layout, in one place.
 *
 * tables | sense ring | mic ring | render ring, each ring rounded up to a DART
 * page.  The offsets used to be recomputed at each call site with the same
 * arithmetic written twice; they are helpers now because a third stream made
 * that a question of when, not whether, the two copies would disagree -- and
 * a wrong offset here hands the DART a mapping that overlaps another stream's
 * buffer, which is a bus master writing over live audio with no diagnostic.
 */
static ULONG64 AppleMcaArenaSenseBytes(ULONG SensePeriods)
{
    return AppleMcaAlignUp64((ULONG64)NTASI_MCA_SENSE_PERIOD_FRAMES * 24u *
                                 SensePeriods,
                             NTASI_MCA_DART_PAGE_SIZE);
}

static ULONG64 AppleMcaArenaMicBytes(VOID)
{
    return AppleMcaAlignUp64((ULONG64)NTASI_MCA_MIC_PERIOD_FRAMES * 4u *
                                 NTASI_MCA_MIC_PERIODS,
                             NTASI_MCA_DART_PAGE_SIZE);
}

/*
 * 24 bytes a frame: six amplifier slots of 32-bit words.  Written out rather
 * than computed from the descriptor because these three helpers run before any
 * descriptor is chosen and their results decide how big one contiguous
 * allocation has to be -- the same reason the sense figure above is written
 * out.  A drift between this and ntasi_mca_render_frame_bytes() cannot corrupt
 * anything: AppleMcaDmaSetupRender refuses with STATUS_BUFFER_TOO_SMALL when
 * the real geometry does not fit in the region reserved here.
 */
static ULONG64 AppleMcaArenaRenderBytes(VOID)
{
    return AppleMcaAlignUp64((ULONG64)NTASI_MCA_RENDER_PERIOD_FRAMES * 24u *
                                 NTASI_MCA_RENDER_PERIODS,
                             NTASI_MCA_DART_PAGE_SIZE);
}

static ULONG64 AppleMcaArenaHeadphoneBytes(VOID)
{
    return AppleMcaAlignUp64((ULONG64)NTASI_MCA_HEADPHONE_PERIOD_FRAMES * 8u *
                                 NTASI_MCA_HEADPHONE_PERIODS,
                             NTASI_MCA_DART_PAGE_SIZE);
}

static ULONG64 AppleMcaArenaMicOffset(ULONG SensePeriods)
{
    return NTASI_MCA_ARENA_TABLE_BYTES + AppleMcaArenaSenseBytes(SensePeriods);
}

static ULONG64 AppleMcaArenaRenderOffset(ULONG SensePeriods)
{
    return AppleMcaArenaMicOffset(SensePeriods) + AppleMcaArenaMicBytes();
}

static ULONG64 AppleMcaArenaHeadphoneOffset(ULONG SensePeriods)
{
    return AppleMcaArenaRenderOffset(SensePeriods) + AppleMcaArenaRenderBytes();
}

static ULONG AppleMcaArenaBytes(ULONG SensePeriods)
{
    return (ULONG)(AppleMcaArenaHeadphoneOffset(SensePeriods) +
                   AppleMcaArenaHeadphoneBytes());
}

static VOID AppleMcaDmaFreeArena(PNTASI_MCA_ADAPTER Adapter)
{
    if (Adapter->DmaArenaRaw != NULL) {
        MmFreeContiguousMemorySpecifyCache(
            Adapter->DmaArenaRaw, Adapter->DmaArenaRawLength,
            Adapter->IsT8103 ? MmNonCached : MmCached);
        Adapter->DmaArenaRaw = NULL;
        Adapter->DmaArenaRawLength = 0;
    }
    Adapter->DmaArena = NULL;
    Adapter->DmaArenaLength = 0;
    Adapter->DmaArenaPhysical = 0;
}

static NTSTATUS AppleMcaDmaAllocArena(PNTASI_MCA_ADAPTER Adapter, ULONG Bytes)
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS physical;
    ULONG raw_length = Bytes + (ULONG)NTASI_MCA_DART_PAGE_SIZE;
    PUCHAR aligned;

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Adapter->J316s ? NTASI_MCA_T6000_DMA_MAX_PHYSICAL
                                              : NTASI_MCA_DMA_MAX_PHYSICAL);
    boundary.QuadPart = 0;

    Adapter->DmaArenaRaw = MmAllocateContiguousMemorySpecifyCache(
        raw_length, low, high, boundary,
        Adapter->IsT8103 ? MmNonCached : MmCached);
    if (Adapter->DmaArenaRaw == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Adapter->DmaArenaRawLength = raw_length;
    RtlZeroMemory(Adapter->DmaArenaRaw, raw_length);

    /* Windows ARM64 uses 4-KiB OS pages, so MmAllocateContiguousMemory returns
     * a 4-KiB-aligned physical base whose virtual/physical offsets mod 16 KiB
     * differ 75% of the time. Compute the 16-KiB alignment delta from the
     * PHYSICAL base (delta is always in [0, 12 KiB], well inside the extra
     * 16-KiB slack in raw_length) so the DART arena is always 16-KiB aligned
     * physically. */
    {
        PHYSICAL_ADDRESS raw_physical = MmGetPhysicalAddress(Adapter->DmaArenaRaw);
        ULONG64 aligned_physical = AppleMcaAlignUp64(
            (ULONG64)raw_physical.QuadPart, NTASI_MCA_DART_PAGE_SIZE);
        ULONG64 delta = aligned_physical - (ULONG64)raw_physical.QuadPart;

        if (delta > NTASI_MCA_DART_PAGE_SIZE ||
            delta + (ULONG64)Bytes > (ULONG64)raw_length) {
            AppleMcaDmaFreeArena(Adapter);
            return STATUS_INVALID_ADDRESS;
        }
        aligned = (PUCHAR)Adapter->DmaArenaRaw + (SIZE_T)delta;
        physical = MmGetPhysicalAddress(aligned);
        if ((ULONG64)physical.QuadPart != aligned_physical ||
            ((ULONG64)physical.QuadPart & (NTASI_MCA_DART_PAGE_SIZE - 1u)) != 0u) {
            AppleMcaDmaFreeArena(Adapter);
            return STATUS_INVALID_ADDRESS;
        }
    }

    Adapter->DmaArena = aligned;
    Adapter->DmaArenaLength = Bytes;
    Adapter->DmaArenaPhysical = (ULONG64)physical.QuadPart;
    Adapter->Telemetry.DmaArenaPhysical = Adapter->DmaArenaPhysical;
    Adapter->Telemetry.DmaArenaLength = Bytes;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------ the SID-2 domain -- */

/* T6000 has the same 16-KiB DART2 page-table encoding as T8110, with T8020
 * control registers and four TTBRs per SID. At 16-KiB granule each TTBR covers
 * 2048 * 2048 * 16 KiB = 64 GiB (bits [35:0], top = iova >> 36), so the fixed
 * 1 GiB IOVA window (0x40000000) resolves through TTBR0 at L1 entry 32. */
#define MCA_T6000_DART_TCR          (NTASI_MCA_T6000_DART_TCR_BASE + 4u * NTASI_MCA_DART_SID_ADMAC)
#define MCA_T6000_DART_TTBR0        (NTASI_MCA_T6000_DART_TTBR_BASE + 16u * NTASI_MCA_DART_SID_ADMAC)
#define MCA_T6000_DART_ERROR        NTASI_MCA_T6000_DART_ERROR
#define MCA_T6000_DART_LOCK         NTASI_MCA_T6000_DART_LOCK
#define MCA_T6000_DART_LOCKED       NTASI_MCA_T6000_DART_LOCKED
#define MCA_T6000_DART_STRENON      NTASI_MCA_T6000_DART_STRENON
#define MCA_T6000_DART_TLBCMD       0x20u
#define MCA_T6000_DART_TLBSEL       0x34u
#define MCA_T6000_DART_TLBBUSY      (1u << 2)
#define MCA_T6000_DART_TLBFLUSH     (1u << 20)
#define MCA_T6000_DART_TTBR_VALID   NTASI_MCA_T6000_DART_TTBR_VALID
#define MCA_T6000_DART_TRANSLATE    NTASI_MCA_T6000_DART_TRANSLATE
#define MCA_T6000_DART_SID_MASK     (1u << NTASI_MCA_DART_SID_ADMAC)

C_ASSERT(NTASI_MCA_DMA_IOVA_BASE == UINT64_C(0x40000000));
C_ASSERT((NTASI_MCA_DMA_IOVA_BASE >> 36) == 0u);
C_ASSERT(((NTASI_MCA_DMA_IOVA_BASE >> 25) & 0x7FFu) == 32u);

static PVOID AppleMcaT6000DartBank(PNTASI_MCA_ADAPTER Adapter, ULONG Bank)
{
    return (PUCHAR)Adapter->Mapped[NTASI_MCA_RES_SIO_DART] +
           Bank * NTASI_MCA_J316S_DART_STRIDE;
}

static NTSTATUS AppleMcaT6000DartFlush(PVOID Dart)
{
    ULONG waited;

    for (waited = 0; waited < 1000u; waited++) {
        if ((AppleMcaRead32(Dart, MCA_T6000_DART_TLBCMD) &
             MCA_T6000_DART_TLBBUSY) == 0)
            break;
        KeStallExecutionProcessor(1);
    }
    if (waited == 1000u)
        return STATUS_IO_TIMEOUT;

    AppleMcaWrite32(Dart, MCA_T6000_DART_TLBSEL, MCA_T6000_DART_SID_MASK);
    AppleMcaWrite32(Dart, MCA_T6000_DART_TLBCMD, MCA_T6000_DART_TLBFLUSH);
    for (waited = 0; waited < 1000u; waited++) {
        if ((AppleMcaRead32(Dart, MCA_T6000_DART_TLBCMD) &
             MCA_T6000_DART_TLBBUSY) == 0)
            return STATUS_SUCCESS;
        KeStallExecutionProcessor(1);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS AppleMcaT6000DartValidate(PNTASI_MCA_ADAPTER Adapter)
{
    ULONG bank;

    for (bank = 0; bank < NTASI_MCA_J316S_DART_BANKS; bank++) {
        PVOID dart = AppleMcaT6000DartBank(Adapter, bank);
        ULONG params = AppleMcaRead32(dart, NTASI_MCA_DART_PARAMS1_OFFSET);
        ULONG lock = AppleMcaRead32(dart, MCA_T6000_DART_LOCK);
        ULONG tcr = AppleMcaRead32(dart, MCA_T6000_DART_TCR);
        uint32_t ttbr[NTASI_MCA_T6000_DART_TTBR_COUNT];
        uint32_t first_ttbr = 0u;
        ULONG j;
        int verdict;

        for (j = 0; j < NTASI_MCA_T6000_DART_TTBR_COUNT; j++) {
            ttbr[j] = AppleMcaRead32(dart, MCA_T6000_DART_TTBR0 + j * 4u);
        }

        Adapter->Telemetry.DartParams[bank] = params;
        Adapter->Telemetry.DartProtect = lock;
        Adapter->Telemetry.DartTcrBefore = tcr;
        verdict = ntasi_mca_t6000_dart_validate_bank(params, lock, tcr, ttbr,
                                                     &first_ttbr);
        if (first_ttbr != 0u) {
            Adapter->Telemetry.DartTtbrBefore = first_ttbr;
        }
        if (verdict == NTASI_MCA_T6000_DART_ERR_PAGE_SIZE)
            return STATUS_NOT_SUPPORTED;
        if (verdict == NTASI_MCA_T6000_DART_ERR_LOCKED)
            return STATUS_ACCESS_DENIED;
        if (verdict != NTASI_MCA_T6000_DART_OK)
            return STATUS_DEVICE_BUSY;
    }
    return STATUS_SUCCESS;
}

static VOID AppleMcaT6000DartUninstall(PNTASI_MCA_ADAPTER Adapter, ULONG Installed)
{
    ULONG bank;

    for (bank = 0; bank < Installed; bank++) {
        PVOID dart = AppleMcaT6000DartBank(Adapter, bank);
        ULONG j;

        AppleMcaModify32(dart, MCA_T6000_DART_STRENON, MCA_T6000_DART_SID_MASK, 0);
        AppleMcaWrite32(dart, MCA_T6000_DART_TCR, 0);
        for (j = 0; j < NTASI_MCA_T6000_DART_TTBR_COUNT; j++) {
            AppleMcaWrite32(dart, MCA_T6000_DART_TTBR0 + j * 4u, 0);
        }
        KeMemoryBarrier();
        (VOID)AppleMcaT6000DartFlush(dart);
    }
}

static NTSTATUS AppleMcaT6000DartInstall(PNTASI_MCA_ADAPTER Adapter, ULONG Ttbr)
{
    ULONG bank;

    for (bank = 0; bank < NTASI_MCA_J316S_DART_BANKS; bank++) {
        PVOID dart = AppleMcaT6000DartBank(Adapter, bank);
        ULONG err;
        ULONG j;
        NTSTATUS status;

        AppleMcaModify32(dart, MCA_T6000_DART_STRENON, MCA_T6000_DART_SID_MASK, 0);
        AppleMcaWrite32(dart, MCA_T6000_DART_TCR, 0);
        err = AppleMcaRead32(dart, MCA_T6000_DART_ERROR);
        if (err != 0u) {
            AppleMcaWrite32(dart, MCA_T6000_DART_ERROR, err);
        }
        AppleMcaWrite32(dart, MCA_T6000_DART_TTBR0, Ttbr);
        for (j = 1u; j < NTASI_MCA_T6000_DART_TTBR_COUNT; j++) {
            AppleMcaWrite32(dart, MCA_T6000_DART_TTBR0 + j * 4u, 0);
        }
        KeMemoryBarrier();
        AppleMcaWrite32(dart, MCA_T6000_DART_TCR, MCA_T6000_DART_TRANSLATE);
        status = AppleMcaT6000DartFlush(dart);
        if (NT_SUCCESS(status)) {
            AppleMcaModify32(dart, MCA_T6000_DART_STRENON,
                             MCA_T6000_DART_SID_MASK, MCA_T6000_DART_SID_MASK);
            Adapter->Telemetry.DartTcrAfter = AppleMcaRead32(dart, MCA_T6000_DART_TCR);
            Adapter->Telemetry.DartTtbrAfter = AppleMcaRead32(dart, MCA_T6000_DART_TTBR0);
            if (Adapter->Telemetry.DartTcrAfter != MCA_T6000_DART_TRANSLATE ||
                Adapter->Telemetry.DartTtbrAfter != Ttbr ||
                (AppleMcaRead32(dart, MCA_T6000_DART_STRENON) &
                 MCA_T6000_DART_SID_MASK) == 0)
                status = STATUS_DEVICE_HARDWARE_ERROR;
        }
        if (!NT_SUCCESS(status)) {
            AppleMcaT6000DartUninstall(Adapter, bank + 1u);
            return status;
        }
    }

    Adapter->DartInstalled = TRUE;
    Adapter->Telemetry.DartInstalled = TRUE;
    return STATUS_SUCCESS;
}

/*
 * Everything that must be true before this driver writes a single DART
 * register.  Each check is a separate refusal because each says something
 * different about who owns the hardware.
 */
static NTSTATUS AppleMcaDartValidate(PNTASI_MCA_ADAPTER Adapter)
{
    PVOID dart = Adapter->Mapped[NTASI_MCA_RES_SIO_DART];
    ULONG page_shift;
    ULONG sid_count;
    ULONG i;

    if (dart == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Adapter->IsT8103) {
        if (Adapter->MappedLength[NTASI_MCA_RES_SIO_DART] < 0x400u) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Adapter->Telemetry.DartParams[0] = AppleMcaRead32(dart, 0x00u);
        Adapter->Telemetry.DartParams[1] = AppleMcaRead32(dart, 0x04u);
        Adapter->Telemetry.DartProtect = AppleMcaRead32(dart, NTASI_DART_T8020_CONFIG);
        Adapter->Telemetry.DartTcrBefore =
            AppleMcaRead32(dart, NTASI_DART_T8020_TCR(NTASI_MCA_DART_SID_ADMAC));
        Adapter->Telemetry.DartTtbrBefore =
            AppleMcaRead32(dart, NTASI_DART_T8020_TTBR(NTASI_MCA_DART_SID_ADMAC));

        if ((Adapter->Telemetry.DartProtect & NTASI_DART_T8020_CONFIG_LOCK) != 0u) {
            return STATUS_ACCESS_DENIED;
        }
        if ((Adapter->Telemetry.DartTtbrBefore & NTASI_DART_T8020_TTBR_VALID) != 0u &&
            (Adapter->Telemetry.DartTcrBefore & NTASI_DART_T8020_TCR_TRANSLATE) != 0u) {
            return STATUS_DEVICE_BUSY;
        }
        return STATUS_SUCCESS;
    }
    if (Adapter->J316s)
        return AppleMcaT6000DartValidate(Adapter);
    if (Adapter->MappedLength[NTASI_MCA_RES_SIO_DART] <
        ntasi_mca_dart_ttbr_offset(NTASI_MCA_DART_SID_ADMAC) + sizeof(ULONG)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (i = 0; i < 4u; i++) {
        Adapter->Telemetry.DartParams[i] = AppleMcaRead32(dart, i * 4u);
    }
    Adapter->Telemetry.DartProtect =
        AppleMcaRead32(dart, NTASI_MCA_DART_PROTECT_OFFSET);
    Adapter->Telemetry.DartTcrBefore =
        AppleMcaRead32(dart, ntasi_mca_dart_tcr_offset(NTASI_MCA_DART_SID_ADMAC));
    Adapter->Telemetry.DartTtbrBefore =
        AppleMcaRead32(dart, ntasi_mca_dart_ttbr_offset(NTASI_MCA_DART_SID_ADMAC));

    page_shift = (Adapter->Telemetry.DartParams[0] &
                  NTASI_MCA_DART_PARAMS1_LOG2_PAGE_SIZE_MASK) >>
                 NTASI_MCA_DART_PARAMS1_LOG2_PAGE_SIZE_SHIFT;
    if (page_shift != NTASI_MCA_DART_PAGE_SHIFT) {
        /* The page tables this driver builds are 16-KiB-granule tables.  A
         * different granule means a different table shape, not a tunable. */
        return STATUS_NOT_SUPPORTED;
    }

    sid_count = Adapter->Telemetry.DartParams[3] & NTASI_MCA_DART_PARAMS4_SID_COUNT_MASK;
    if (sid_count <= NTASI_MCA_DART_SID_ADMAC) {
        return STATUS_NOT_SUPPORTED;
    }

    if ((Adapter->Telemetry.DartProtect & NTASI_MCA_DART_PROTECT_TCR_TTBR) != 0u) {
        /* Firmware locked the translation registers.  Nothing to negotiate. */
        return STATUS_ACCESS_DENIED;
    }

    if ((Adapter->Telemetry.DartTtbrBefore & NTASI_MCA_DART_TTBR_VALID) != 0u &&
        (Adapter->Telemetry.DartTcrBefore & NTASI_MCA_DART_TCR_TRANSLATE_ENABLE) != 0u) {
        /*
         * Somebody -- iBoot, or a SIO firmware still running -- already owns
         * this stream with a real page table.  Overwriting TTBR under a live
         * owner would strand whatever it is translating.  Refuse and record
         * the snapshot so a single boot says what was there.
         */
        return STATUS_DEVICE_BUSY;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS AppleMcaDartInstall(PNTASI_MCA_ADAPTER Adapter)
{
    PVOID dart = Adapter->Mapped[NTASI_MCA_RES_SIO_DART];
    PUCHAR arena = (PUCHAR)Adapter->DmaArena;
    ULONG64 l1_physical = Adapter->DmaArenaPhysical;
    ULONG64 l2_physical = Adapter->DmaArenaPhysical + NTASI_MCA_DART_PAGE_SIZE;
    ULONG tcr_offset = ntasi_mca_dart_tcr_offset(NTASI_MCA_DART_SID_ADMAC);
    ULONG ttbr_offset = ntasi_mca_dart_ttbr_offset(NTASI_MCA_DART_SID_ADMAC);
    uint32_t ttbr = 0;
    NTSTATUS status;
    int rc;

    if (Adapter->IsT8103) {
        UINT64 *l1 = (UINT64 *)arena;
        UINT64 *l2 = (UINT64 *)(arena + NTASI_MCA_DART_PAGE_SIZE);
        ULONG pages = (Adapter->DmaArenaLength - NTASI_MCA_ARENA_TABLE_BYTES) >>
                      NTASI_MCA_DART_PAGE_SHIFT;
        ULONG p;

        if (((l1_physical | l2_physical) & ~0xFFFFFFFFFull) != 0ull) {
            return STATUS_INVALID_ADDRESS;
        }
        /* L1 slot 32 covers IOVA [0x40000000, 0x42000000). */
        l1[NTASI_MCA_DMA_IOVA_BASE >> 25] = l2_physical | NTASI_DART_T8020_L1_VALID;
        for (p = 0; p < pages && p < 2048u; p++) {
            ULONG64 pa = Adapter->DmaArenaPhysical + NTASI_MCA_ARENA_TABLE_BYTES +
                         ((ULONG64)p << NTASI_MCA_DART_PAGE_SHIFT);
            l2[p] = pa | NTASI_DART_T8020_L2_FLAGS;
        }
        KeMemoryBarrier();

        ttbr = NTASI_DART_T8020_TTBR_VALID | (uint32_t)(l1_physical >> 12);
        AppleMcaWrite32(dart, NTASI_DART_T8020_TCR(NTASI_MCA_DART_SID_ADMAC), 0);
        AppleMcaWrite32(dart, NTASI_DART_T8020_TTBR(NTASI_MCA_DART_SID_ADMAC), ttbr);
        AppleMcaModify32(dart, NTASI_DART_T8020_ENABLED_STREAMS,
                         1u << NTASI_MCA_DART_SID_ADMAC,
                         1u << NTASI_MCA_DART_SID_ADMAC);
        AppleMcaWrite32(dart, NTASI_DART_T8020_TCR(NTASI_MCA_DART_SID_ADMAC),
                        NTASI_DART_T8020_TCR_TRANSLATE);
        KeMemoryBarrier();

        status = AppleMcaDartFlush(Adapter);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        Adapter->Telemetry.DartTcrAfter =
            AppleMcaRead32(dart, NTASI_DART_T8020_TCR(NTASI_MCA_DART_SID_ADMAC));
        Adapter->Telemetry.DartTtbrAfter =
            AppleMcaRead32(dart, NTASI_DART_T8020_TTBR(NTASI_MCA_DART_SID_ADMAC));
        if ((Adapter->Telemetry.DartTcrAfter & NTASI_DART_T8020_TCR_TRANSLATE) == 0u ||
            Adapter->Telemetry.DartTtbrAfter != ttbr) {
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        Adapter->DartInstalled = TRUE;
        Adapter->Telemetry.DartInstalled = TRUE;
        return STATUS_SUCCESS;
    }

    rc = ntasi_dart_runtime_init(&Adapter->Dart, (UINT64 *)arena,
                                 (UINT64 *)(arena + NTASI_MCA_DART_PAGE_SIZE),
                                 l1_physical, l2_physical, NTASI_MCA_DMA_IOVA_BASE,
                                 Adapter->DartUsed);
    if (rc != NTASI_DART_RUNTIME_OK) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Adapter->J316s) {
        if (ntasi_mca_t6000_dart_encode_ttbr(l1_physical, &ttbr) !=
            NTASI_MCA_DMA_OK) {
            return STATUS_INVALID_ADDRESS;
        }
        KeMemoryBarrier();
        return AppleMcaT6000DartInstall(Adapter, ttbr);
    }

    if (ntasi_mca_dart_encode_ttbr(l1_physical, &ttbr) != NTASI_MCA_DMA_OK) {
        return STATUS_INVALID_ADDRESS;
    }

    /* The tables must be visible before the hardware is pointed at them. */
    KeMemoryBarrier();

    AppleMcaWrite32(dart, ttbr_offset, ttbr);
    /*
     * TRANSLATE_ENABLE with both bypass bits explicitly clear.  If the stream
     * was in bypass this is the write that closes it, which is the direction
     * we are always willing to move in.
     */
    AppleMcaWrite32(dart, tcr_offset, NTASI_MCA_DART_TCR_TRANSLATE_ENABLE);
    AppleMcaWrite32(dart, NTASI_MCA_DART_STREAM_ENABLE_OFFSET,
                    ntasi_mca_dart_stream_bit(NTASI_MCA_DART_SID_ADMAC));
    KeMemoryBarrier();

    status = AppleMcaDartFlush(Adapter);
    if (!NT_SUCCESS(status)) {
        AppleMcaWrite32(dart, NTASI_MCA_DART_STREAM_DISABLE_OFFSET,
                        ntasi_mca_dart_stream_bit(NTASI_MCA_DART_SID_ADMAC));
        AppleMcaWrite32(dart, tcr_offset, 0);
        AppleMcaWrite32(dart, ttbr_offset, 0);
        return status;
    }

    Adapter->Telemetry.DartTcrAfter = AppleMcaRead32(dart, tcr_offset);
    Adapter->Telemetry.DartTtbrAfter = AppleMcaRead32(dart, ttbr_offset);

    if ((Adapter->Telemetry.DartTcrAfter & NTASI_MCA_DART_TCR_TRANSLATE_ENABLE) == 0u ||
        Adapter->Telemetry.DartTtbrAfter != ttbr) {
        /* The registers did not take.  Do not start a bus master against a
         * translation we cannot confirm. */
        AppleMcaWrite32(dart, NTASI_MCA_DART_STREAM_DISABLE_OFFSET,
                        ntasi_mca_dart_stream_bit(NTASI_MCA_DART_SID_ADMAC));
        AppleMcaWrite32(dart, tcr_offset, 0);
        AppleMcaWrite32(dart, ttbr_offset, 0);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    Adapter->DartInstalled = TRUE;
    Adapter->Telemetry.DartInstalled = TRUE;
    return STATUS_SUCCESS;
}

static VOID AppleMcaDartUninstall(PNTASI_MCA_ADAPTER Adapter)
{
    PVOID dart = Adapter->Mapped[NTASI_MCA_RES_SIO_DART];

    if (!Adapter->DartInstalled || dart == NULL) {
        return;
    }

    if (Adapter->IsT8103) {
        AppleMcaWrite32(dart, NTASI_DART_T8020_TCR(NTASI_MCA_DART_SID_ADMAC), 0);
        AppleMcaWrite32(dart, NTASI_DART_T8020_TTBR(NTASI_MCA_DART_SID_ADMAC), 0);
        AppleMcaModify32(dart, NTASI_DART_T8020_ENABLED_STREAMS,
                         1u << NTASI_MCA_DART_SID_ADMAC, 0);
        KeMemoryBarrier();
        (VOID)AppleMcaDartFlush(Adapter);
    } else if (Adapter->J316s) {
        AppleMcaT6000DartUninstall(Adapter, NTASI_MCA_J316S_DART_BANKS);
    } else {
        AppleMcaWrite32(dart, NTASI_MCA_DART_STREAM_DISABLE_OFFSET,
                        ntasi_mca_dart_stream_bit(NTASI_MCA_DART_SID_ADMAC));
        AppleMcaWrite32(dart, ntasi_mca_dart_tcr_offset(NTASI_MCA_DART_SID_ADMAC), 0);
        AppleMcaWrite32(dart, ntasi_mca_dart_ttbr_offset(NTASI_MCA_DART_SID_ADMAC), 0);
        KeMemoryBarrier();
        (VOID)AppleMcaDartFlush(Adapter);
    }

    Adapter->DartInstalled = FALSE;
    Adapter->Telemetry.DartInstalled = FALSE;
}

/* ------------------------------------------------------------- public --- */

NTSTATUS AppleMcaDmaStart(PNTASI_MCA_ADAPTER Adapter)
{
    static const ULONG periods[2] = { NTASI_MCA_SENSE_PERIODS,
                                      NTASI_MCA_SENSE_PERIODS_MIN };
    NTSTATUS status;
    ULONG i;

    if (!Adapter->CaptureResourcesPresent) {
        Adapter->Telemetry.DmaStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    status = AppleMcaDartValidate(Adapter);
    Adapter->Telemetry.DartStatus = status;
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (Adapter->J316s) {
        PVOID admac = Adapter->Mapped[NTASI_MCA_RES_ADMAC];
        ULONG tx = ntasi_mca_headphone_render.admac_channel;
        ULONG rx = ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_MIC].admac_channel;

        /* Only our two jack channels, after checking neither DART bank has
         * a firmware owner. START and STOP themselves are write-only. */
        AppleMcaWrite32(admac, ntasi_admac_reg_stop_for(tx),
                         ntasi_admac_start_stop_bit(tx));
        AppleMcaWrite32(admac, ntasi_admac_reg_stop_for(rx),
                         ntasi_admac_start_stop_bit(rx));
        KeMemoryBarrier();
    }

    status = STATUS_INSUFFICIENT_RESOURCES;
    for (i = 0; i < RTL_NUMBER_OF(periods); i++) {
        status = AppleMcaDmaAllocArena(Adapter, AppleMcaArenaBytes(periods[i]));
        if (NT_SUCCESS(status)) {
            Adapter->SensePeriods = periods[i];
            break;
        }
    }
    Adapter->Telemetry.DmaStatus = status;
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = AppleMcaDartInstall(Adapter);
    Adapter->Telemetry.DartStatus = status;
    if (!NT_SUCCESS(status)) {
        AppleMcaDmaFreeArena(Adapter);
        return status;
    }

    /* Everything past the two table pages is available for ring buffers. */
    Adapter->AdmacRxCarveoutBitmap = 0;
    Adapter->AdmacTxCarveoutBitmap = 0;
    return STATUS_SUCCESS;
}

VOID AppleMcaDmaStop(PNTASI_MCA_ADAPTER Adapter)
{
    if (Adapter->DmaResourceLock != NULL) {
        WdfWaitLockAcquire(Adapter->DmaResourceLock, NULL);
    }

    AppleMcaDartUninstall(Adapter);
    AppleMcaDmaFreeArena(Adapter);

    /*
     * Forget all rings.  Their BufferVa points into the arena that has just
     * been freed and their IOVAs into a domain that no longer exists; a stale
     * `Configured` would let a later start reuse either.
     */
    RtlZeroMemory(&Adapter->Sense, sizeof(Adapter->Sense));
    RtlZeroMemory(&Adapter->Mic, sizeof(Adapter->Mic));
    RtlZeroMemory(&Adapter->HeadphoneRender, sizeof(Adapter->HeadphoneRender));
    RtlZeroMemory(&Adapter->Dart, sizeof(Adapter->Dart));
    RtlZeroMemory(Adapter->DartUsed, sizeof(Adapter->DartUsed));
    Adapter->AdmacRxCarveoutBitmap = 0;
    Adapter->AdmacTxCarveoutBitmap = 0;

    if (Adapter->DmaResourceLock != NULL) {
        WdfWaitLockRelease(Adapter->DmaResourceLock);
    }
}

NTSTATUS AppleMcaDmaSetupCapture(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_CAPTURE Cap,
                                 const struct ntasi_mca_capture_desc *Desc,
                                 ULONG PeriodFrames, ULONG Periods, ULONG SampleRate)
{
    struct ntasi_mca_ring_cfg cfg;
    ULONG frame_bytes;
    uint64_t mapped_bytes;
    uint64_t offset;
    uint64_t iova = 0;
    uint32_t carveout = 0;
    uint32_t sram_size;
    NTSTATUS status;

    if (Adapter->DmaResourceLock == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (ntasi_mca_capture_validate(Desc) != NTASI_MCA_CAPTURE_OK) {
        return STATUS_INVALID_PARAMETER;
    }

    frame_bytes = ntasi_mca_capture_frame_bytes(Desc);
    if (frame_bytes == 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(Adapter->DmaResourceLock, NULL);
    if (!Adapter->DartInstalled || Adapter->DmaArena == NULL) {
        WdfWaitLockRelease(Adapter->DmaResourceLock);
        return STATUS_DEVICE_NOT_READY;
    }

    /*
     * Ring buffers are carved sequentially from the arena, after the two table
     * pages, each rounded up to a DART page.  Cap->BufferVa is the host view
     * and Cap->BufferIova is what ADMAC is given; they must never be confused,
     * which is why they have different types in the struct.
     */
    offset = (Cap == &Adapter->Mic)
                 ? AppleMcaArenaMicOffset(Adapter->SensePeriods)
                 : NTASI_MCA_ARENA_TABLE_BYTES;

    mapped_bytes = AppleMcaAlignUp64((ULONG64)PeriodFrames * frame_bytes * Periods,
                                     NTASI_MCA_DART_PAGE_SIZE);
    if (offset + mapped_bytes > Adapter->DmaArenaLength) {
        WdfWaitLockRelease(Adapter->DmaResourceLock);
        return STATUS_BUFFER_TOO_SMALL;
    }

    if (ntasi_dart_runtime_map(&Adapter->Dart, Adapter->DmaArenaPhysical + offset,
                               mapped_bytes, &iova) != NTASI_DART_RUNTIME_OK) {
        WdfWaitLockRelease(Adapter->DmaResourceLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    KeMemoryBarrier();
    status = AppleMcaDartFlush(Adapter);
    if (!NT_SUCCESS(status)) {
        (VOID)ntasi_dart_runtime_unmap(&Adapter->Dart, iova, mapped_bytes);
        KeMemoryBarrier();
        (VOID)AppleMcaDartFlush(Adapter);
        WdfWaitLockRelease(Adapter->DmaResourceLock);
        return status;
    }

    RtlZeroMemory(&cfg, sizeof(cfg));
    cfg.channel = Desc->admac_channel;
    cfg.playback = false;
    cfg.iova_base = iova;
    cfg.period_bytes = PeriodFrames * frame_bytes;
    cfg.periods = Periods;
    cfg.frame_bytes = frame_bytes;

    if (ntasi_mca_ring_init(&Cap->Ring, &cfg) != NTASI_MCA_DMA_OK) {
        (VOID)ntasi_dart_runtime_unmap(&Adapter->Dart, iova, mapped_bytes);
        KeMemoryBarrier();
        (VOID)AppleMcaDartFlush(Adapter);
        WdfWaitLockRelease(Adapter->DmaResourceLock);
        return STATUS_INVALID_PARAMETER;
    }

    /* One 2-KiB SRAM block per receive channel, from the controller's own
     * reported RX SRAM size. */
    sram_size = (uint32_t)Adapter->Telemetry.AdmacRxSramSize;
    if (ntasi_admac_alloc_carveout(sram_size, &Adapter->AdmacRxCarveoutBitmap,
                                   &carveout) != NTASI_ADMAC_OK) {
        (VOID)ntasi_dart_runtime_unmap(&Adapter->Dart, iova, mapped_bytes);
        KeMemoryBarrier();
        (VOID)AppleMcaDartFlush(Adapter);
        WdfWaitLockRelease(Adapter->DmaResourceLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Cap->Desc = Desc;
    Cap->BufferVa = (PUCHAR)Adapter->DmaArena + offset;
    Cap->BufferIova = iova;
    Cap->BufferLength = (ULONG)mapped_bytes;
    Cap->Carveout = carveout;
    Cap->SampleRate = SampleRate;
    Cap->Configured = TRUE;
    Cap->Running = FALSE;
    RtlZeroMemory(Cap->BufferVa, Cap->BufferLength);

    if (Cap == &Adapter->Sense) {
        Adapter->Telemetry.SenseIova = iova;
    } else {
        Adapter->Telemetry.MicIova = iova;
    }
    WdfWaitLockRelease(Adapter->DmaResourceLock);
    return STATUS_SUCCESS;
}

NTSTATUS AppleMcaDmaConfigureHardware(PNTASI_MCA_ADAPTER Adapter,
                                      PNTASI_MCA_CAPTURE Cap)
{
    struct ntasi_mca_capture_write plan[NTASI_MCA_CAPTURE_MAX_PLAN];
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    PVOID sw = Adapter->Mapped[NTASI_MCA_RES_MCA_SWITCH];
    PVOID admac = Adapter->Mapped[NTASI_MCA_RES_ADMAC];
    ULONG cl_off;
    uint32_t adapter_offset = 0;
    uint32_t adapter_value = 0;
    size_t count = 0;
    size_t i;

    if (!Cap->Configured || clusters == NULL || sw == NULL || admac == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    cl_off = ntasi_mca_cluster_offset(Cap->Desc->cluster);

    if (ntasi_mca_capture_build_serdes_plan(Cap->Desc, plan, RTL_NUMBER_OF(plan),
                                            &count) != NTASI_MCA_CAPTURE_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < count; i++) {
        AppleMcaModify32(clusters, cl_off + plan[i].offset, plan[i].mask,
                         plan[i].value);
    }

    /*
     * On MacBook Pro 14" (J314/J414/J514), the six amplifiers are split across
     * MCA port 0 (left 3 amps on i2c1) and MCA port 1 (right 3 amps on i2c3),
     * with complementary sdout_zero_mask masks so mca0 RXA ORs both ports' I/V
     * sense streams onto a single 12-slot TDM bus (mca_fe_get_portmask).
     */
    if (!Adapter->J316s && !Adapter->IsT8103 && Cap == &Adapter->Sense &&
        NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT < Adapter->ClusterCount) {
        ULONG port_mask =
            (1u << NTASI_MCA_J414S_SPEAKER_CLUSTER_LEFT) |
            (1u << NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT);
        AppleMcaWrite32(clusters,
                        cl_off + ntasi_mca_capture_serdes_offset(Cap->Desc) +
                            NTASI_MCA_REG_RX_SERDES_PORT,
                        port_mask);
    }

    if (ntasi_mca_capture_dma_adapter(Cap->Desc, &adapter_offset, &adapter_value) !=
        NTASI_MCA_CAPTURE_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    AppleMcaWrite32(sw, adapter_offset, adapter_value);

    if (ntasi_mca_capture_build_admac_plan(Cap->Desc, NTASI_ADMAC_T6020_AUDIO_IRQ_IDX,
                                           Cap->Carveout, plan, RTL_NUMBER_OF(plan),
                                           &count) != NTASI_MCA_CAPTURE_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < count; i++) {
        AppleMcaWrite32(admac, plan[i].offset, plan[i].value);
    }

    /* Mask every cluster interrupt as well: no AIC line is connected. */
    AppleMcaWrite32(clusters, cl_off + NTASI_MCA_REG_INTMASK, 0xFFFFFFFFu);
    return STATUS_SUCCESS;
}

NTSTATUS AppleMcaDmaStartCapture(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_CAPTURE Cap)
{
    struct ntasi_mca_capture_write plan[NTASI_MCA_CAPTURE_MAX_PLAN];
    struct ntasi_mca_capture_write enable;
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    PVOID admac = Adapter->Mapped[NTASI_MCA_RES_ADMAC];
    ULONG cl_off;
    ULONG ch;
    size_t count = 0;
    size_t rst_after = 0;
    size_t settle_after = 0;
    size_t i;
    ULONG primed = 0;

    if (!Cap->Configured || clusters == NULL || admac == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    /*
     * The last line of defence before a bus master starts.  Everything below
     * assumes a capture channel; assert it here rather than trusting that the
     * table has not been edited.
     */
    if (ntasi_mca_capture_validate(Cap->Desc) != NTASI_MCA_CAPTURE_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ch = Cap->Desc->admac_channel;
    if (ntasi_admac_chan_direction(ch) != NTASI_ADMAC_DEV_TO_MEM) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    cl_off = ntasi_mca_cluster_offset(Cap->Desc->cluster);

    if (ntasi_mca_capture_build_trigger_plan(Cap->Desc, plan, RTL_NUMBER_OF(plan),
                                             &count, &rst_after,
                                             &settle_after) != NTASI_MCA_CAPTURE_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < count; i++) {
        AppleMcaModify32(clusters, cl_off + plan[i].offset, plan[i].mask,
                         plan[i].value);
        if (i + 1u == rst_after) {
            KeStallExecutionProcessor(NTASI_MCA_EARLY_TRIGGER_RST_DELAY_US);
        }
        if (i + 1u == settle_after) {
            KeStallExecutionProcessor(NTASI_MCA_EARLY_TRIGGER_SETTLE_US);
        }
    }

    /* Rings out of reset, then prime as many descriptors as will fit. */
    AppleMcaWrite32(admac, ntasi_admac_reg_chan_ctl(ch),
                    NTASI_ADMAC_CHAN_CTL_RST_RINGS);
    AppleMcaWrite32(admac, ntasi_admac_reg_chan_ctl(ch), 0);

    ntasi_mca_ring_set_started(&Cap->Ring, true);
    for (;;) {
        ULONG ring_value = AppleMcaRead32(admac, ntasi_admac_reg_desc_ring(ch));
        uint64_t addr = 0;
        uint32_t words[4];
        size_t w;

        if (ntasi_mca_ring_submit(&Cap->Ring, ring_value, &addr, words) !=
            NTASI_MCA_DMA_OK) {
            break;
        }
        for (w = 0; w < 4u; w++) {
            AppleMcaWrite32(admac, ntasi_admac_reg_desc_write(ch), words[w]);
        }
        primed++;
    }

    if (primed == 0u) {
        ntasi_mca_ring_set_started(&Cap->Ring, false);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    KeMemoryBarrier();
    AppleMcaWrite32(admac, ntasi_admac_reg_start_for(ch),
                    ntasi_admac_start_stop_bit(ch));

    /* Only now does the receive SERDES go live. */
    ntasi_mca_capture_serdes_enable(Cap->Desc, &enable);
    AppleMcaModify32(clusters, cl_off + enable.offset, enable.mask, enable.value);

    Cap->Running = TRUE;
    return STATUS_SUCCESS;
}

VOID AppleMcaDmaStopCapture(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_CAPTURE Cap)
{
    struct ntasi_mca_capture_write disable;
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    PVOID admac = Adapter->Mapped[NTASI_MCA_RES_ADMAC];
    ULONG ch;

    if (!Cap->Configured || Cap->Desc == NULL) {
        return;
    }
    ch = Cap->Desc->admac_channel;

    if (clusters != NULL && (Cap != &Adapter->Mic || Adapter->JackClusterPowered)) {
        ntasi_mca_capture_serdes_disable(Cap->Desc, &disable);
        AppleMcaModify32(clusters, ntasi_mca_cluster_offset(Cap->Desc->cluster) +
                                       disable.offset,
                         disable.mask, disable.value);
    }
    if (admac != NULL) {
        AppleMcaWrite32(admac, ntasi_admac_reg_stop_for(ch),
                        ntasi_admac_start_stop_bit(ch));
        AppleMcaWrite32(admac, ntasi_admac_reg_chan_ctl(ch),
                        NTASI_ADMAC_CHAN_CTL_RST_RINGS);
        AppleMcaWrite32(admac, ntasi_admac_reg_chan_ctl(ch), 0);
    }

    ntasi_mca_ring_set_started(&Cap->Ring, false);
    Cap->Running = FALSE;
}

ULONG AppleMcaDmaDrain(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_CAPTURE Cap,
                       ULONG64 *OutFirstOffset)
{
    PVOID admac = Adapter->Mapped[NTASI_MCA_RES_ADMAC];
    ULONG ch;
    ULONG reports = 0;
    uint64_t first = 0;

    *OutFirstOffset = 0;
    if (!Cap->Running || admac == NULL || Cap->Ring.faulted) {
        return 0;
    }
    ch = Cap->Desc->admac_channel;

    /*
     * Drain the report ring.  Each report is four words and must be read even
     * though its contents are only useful for diagnostics: leaving reports in
     * the ring stops the controller from posting new ones.
     */
    while (reports < NTASI_ADMAC_RING_DEPTH) {
        ULONG report_ring = AppleMcaRead32(admac, ntasi_admac_reg_report_ring(ch));
        ULONG w;

        if ((report_ring & NTASI_ADMAC_RING_EMPTY) != 0u) {
            break;
        }
        for (w = 0; w < 4u; w++) {
            (VOID)AppleMcaRead32(admac, ntasi_admac_reg_report_read(ch));
        }
        reports++;
    }

    /* Latched ring errors are cleared write-1-to-clear and are fatal for this
     * stream: after one, the accounting can no longer be trusted. */
    {
        ULONG desc_ring = AppleMcaRead32(admac, ntasi_admac_reg_desc_ring(ch));
        ULONG report_ring = AppleMcaRead32(admac, ntasi_admac_reg_report_ring(ch));

        if ((desc_ring & NTASI_ADMAC_RING_ERR) != 0u) {
            AppleMcaWrite32(admac, ntasi_admac_reg_desc_ring(ch), NTASI_ADMAC_RING_ERR);
            ntasi_mca_ring_fault(&Cap->Ring);
        }
        if ((report_ring & NTASI_ADMAC_RING_ERR) != 0u) {
            AppleMcaWrite32(admac, ntasi_admac_reg_report_ring(ch),
                            NTASI_ADMAC_RING_ERR);
            ntasi_mca_ring_fault(&Cap->Ring);
        }
    }

    if (reports == 0u || Cap->Ring.faulted) {
        return 0;
    }

    if (ntasi_mca_ring_reclaim(&Cap->Ring, reports, &first) != NTASI_MCA_DMA_OK) {
        return 0;
    }

    /* Refill before returning, so the controller never runs out of work while
     * the caller is copying data out. */
    for (;;) {
        ULONG ring_value = AppleMcaRead32(admac, ntasi_admac_reg_desc_ring(ch));
        uint64_t addr = 0;
        uint32_t words[4];
        size_t w;

        if (ntasi_mca_ring_submit(&Cap->Ring, ring_value, &addr, words) !=
            NTASI_MCA_DMA_OK) {
            break;
        }
        for (w = 0; w < 4u; w++) {
            AppleMcaWrite32(admac, ntasi_admac_reg_desc_write(ch), words[w]);
        }
    }

    if (Cap == &Adapter->Sense) {
        Adapter->Telemetry.SensePeriodsDone = Cap->Ring.periods_done;
    } else {
        Adapter->Telemetry.MicPeriodsDone = Cap->Ring.periods_done;
    }

    *OutFirstOffset = first;
    return reports;
}

/* ============================================================ the TX side ==
 *
 * The render stream's DMA, kept in this file rather than in AppleMcaRender.c
 * because it is the same arena, the same DART domain and the same ring
 * accounting as the two capture streams, and splitting it would mean two
 * places that know the arena layout.
 *
 * What is NOT here: anything that opens the path from the SERDES to the pins.
 * PORT_ENABLES_TX_DATA and the TX SERDES_STATUS enable both require a render
 * authorisation token, so they live in AppleMcaRender.c next to the code that
 * obtains one.  Everything below can run with the amplifiers in shutdown and
 * produces no sound.
 */

NTSTATUS AppleMcaDmaSetupRender(PNTASI_MCA_ADAPTER Adapter,
                                PNTASI_MCA_RENDER Ren,
                                const struct ntasi_mca_render_desc *Desc,
                                ULONG PeriodFrames, ULONG Periods, ULONG SampleRate)
{
    BOOLEAN is_headphone = (Ren == &Adapter->HeadphoneRender);
    struct ntasi_mca_ring_cfg cfg;
    ULONG frame_bytes;
    ULONG64 offset;
    ULONG64 mapped_bytes;
    uint64_t iova = 0;
    uint32_t carveout = 0;
    uint32_t sram_size;
    PVOID buffer_va;
    NTSTATUS status;

    if (Ren == NULL || Adapter->DmaResourceLock == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (is_headphone) {
        if (Desc != &ntasi_mca_headphone_render ||
            ntasi_mca_render_validate(Desc) != NTASI_MCA_RENDER_OK) {
            return STATUS_ACCESS_DENIED;
        }
    } else if (!Adapter->IsT8103) {
        if (ntasi_mca_render_validate(Desc) != NTASI_MCA_RENDER_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        if (ntasi_mca_render_validate_against_sense(
                Desc, &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE]) !=
            NTASI_MCA_RENDER_OK) {
            return STATUS_INVALID_DEVICE_STATE;
        }
    } else if (Desc == NULL || ntasi_admac_chan_direction(Desc->admac_channel) != NTASI_ADMAC_MEM_TO_DEV) {
        return STATUS_INVALID_PARAMETER;
    }

    frame_bytes = ntasi_mca_render_frame_bytes(Desc);
    if (frame_bytes == 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(Adapter->DmaResourceLock, NULL);
    if (!Adapter->DartInstalled || Adapter->DmaArena == NULL) {
        WdfWaitLockRelease(Adapter->DmaResourceLock);
        return STATUS_DEVICE_NOT_READY;
    }

    offset = is_headphone ? AppleMcaArenaHeadphoneOffset(Adapter->SensePeriods)
                          : AppleMcaArenaRenderOffset(Adapter->SensePeriods);
    mapped_bytes = AppleMcaAlignUp64((ULONG64)PeriodFrames * frame_bytes * Periods,
                                     NTASI_MCA_DART_PAGE_SIZE);
    if (offset + mapped_bytes > Adapter->DmaArenaLength) {
        WdfWaitLockRelease(Adapter->DmaResourceLock);
        return STATUS_BUFFER_TOO_SMALL;
    }

    if (Adapter->IsT8103) {
        iova = NTASI_MCA_DMA_IOVA_BASE + (offset - NTASI_MCA_ARENA_TABLE_BYTES);
    } else {
        if (ntasi_dart_runtime_map(&Adapter->Dart, Adapter->DmaArenaPhysical + offset,
                                   mapped_bytes, &iova) != NTASI_DART_RUNTIME_OK) {
            WdfWaitLockRelease(Adapter->DmaResourceLock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        KeMemoryBarrier();
        status = AppleMcaDartFlush(Adapter);
        if (!NT_SUCCESS(status)) {
            (VOID)ntasi_dart_runtime_unmap(&Adapter->Dart, iova, mapped_bytes);
            KeMemoryBarrier();
            (VOID)AppleMcaDartFlush(Adapter);
            WdfWaitLockRelease(Adapter->DmaResourceLock);
            return status;
        }
    }

    RtlZeroMemory(&cfg, sizeof(cfg));
    cfg.channel = Desc->admac_channel;
    cfg.playback = true;
    cfg.iova_base = iova;
    cfg.period_bytes = PeriodFrames * frame_bytes;
    cfg.periods = Periods;
    cfg.frame_bytes = frame_bytes;

    if (ntasi_mca_ring_init(&Ren->Ring, &cfg) != NTASI_MCA_DMA_OK) {
        if (!Adapter->IsT8103) {
            (VOID)ntasi_dart_runtime_unmap(&Adapter->Dart, iova, mapped_bytes);
            KeMemoryBarrier();
            (VOID)AppleMcaDartFlush(Adapter);
        }
        WdfWaitLockRelease(Adapter->DmaResourceLock);
        return STATUS_INVALID_PARAMETER;
    }

    /* TX SRAM, not RX: the transmit and receive carveout pools are separate
     * and the controller reports their sizes separately. */
    sram_size = (uint32_t)Adapter->Telemetry.AdmacTxSramSize;
    if (ntasi_admac_alloc_carveout(sram_size, &Adapter->AdmacTxCarveoutBitmap,
                                   &carveout) != NTASI_ADMAC_OK) {
        if (!Adapter->IsT8103) {
            (VOID)ntasi_dart_runtime_unmap(&Adapter->Dart, iova, mapped_bytes);
            KeMemoryBarrier();
            (VOID)AppleMcaDartFlush(Adapter);
        }
        WdfWaitLockRelease(Adapter->DmaResourceLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    buffer_va = (PUCHAR)Adapter->DmaArena + offset;
    /*
     * Zeroed, and it matters.  An underrun here does not glitch, it repeats
     * whatever bytes are in the ring -- so the ring's resting content is
     * silence and a late refill is inaudible rather than a buzz.
     */
    RtlZeroMemory(buffer_va, (ULONG)mapped_bytes);

    WdfSpinLockAcquire(Adapter->CaptureLock);
    Ren->Desc = Desc;
    Ren->BufferVa = buffer_va;
    Ren->BufferIova = iova;
    Ren->BufferLength = (ULONG)mapped_bytes;
    Ren->Carveout = carveout;
    Ren->SampleRate = SampleRate;
    Ren->Configured = TRUE;
    Ren->Running = FALSE;
    Ren->PeriodsQueued = 0;
    WdfSpinLockRelease(Adapter->CaptureLock);

    if (!is_headphone) {
        Adapter->Telemetry.RenderIova = iova;
    }
    WdfWaitLockRelease(Adapter->DmaResourceLock);
    return STATUS_SUCCESS;
}

NTSTATUS AppleMcaDmaConfigureRender(PNTASI_MCA_ADAPTER Adapter,
                                    PNTASI_MCA_RENDER Ren,
                                    struct ntasi_mca_render_auth Auth)
{
    BOOLEAN is_headphone = (Ren == &Adapter->HeadphoneRender);
    ntasi_mca_render_write plan[NTASI_MCA_RENDER_MAX_PLAN];
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    PVOID sw = Adapter->Mapped[NTASI_MCA_RES_MCA_SWITCH];
    PVOID admac = Adapter->Mapped[NTASI_MCA_RES_ADMAC];
    ULONG cl_off;
    uint32_t adapter_offset = 0;
    uint32_t adapter_value = 0;
    size_t count = 0;
    size_t i;

    if (Ren == NULL || !Ren->Configured || clusters == NULL || sw == NULL || admac == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    cl_off = ntasi_mca_cluster_offset(Ren->Desc->cluster);

    if (Adapter->IsT8103 && !is_headphone) {
        uint32_t conf_mask = 0, conf_value = 0;
        uint32_t slotmask[4];
        uint32_t bus_width = 0, fifoctl = 0;
        ULONG tx_base = cl_off + NTASI_MCA_CLUSTER_TX_OFF;
        ULONG ch = Ren->Desc->admac_channel;

        if (ntasi_mca_serdes_conf(Ren->Desc->cluster, ntasi_mca_render_slots(Ren->Desc),
                                  Ren->Desc->slot_width, true, &conf_mask,
                                  &conf_value) != NTASI_MCA_OK)
            return STATUS_INVALID_PARAMETER;
        AppleMcaModify32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_CONF, conf_mask,
                         conf_value);
        AppleMcaWrite32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_BITSTART, 1);
        ntasi_mca_tx_slotmask_words(Ren->Desc->slot_mask, Ren->Desc->channels, slotmask);
        AppleMcaWrite32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0x0, slotmask[0]);
        AppleMcaWrite32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0x4, slotmask[1]);
        AppleMcaWrite32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0x8, slotmask[2]);
        AppleMcaWrite32(clusters, tx_base + NTASI_MCA_REG_TX_SERDES_SLOTMASK + 0xc, slotmask[3]);

        if (ntasi_mca_dma_adapter_value(Ren->Desc->channels, Ren->Desc->sample_bits,
                                        &adapter_value) != NTASI_MCA_OK)
            return STATUS_INVALID_PARAMETER;
        AppleMcaWrite32(sw, ntasi_mca_dma_adapter_a_offset(Ren->Desc->cluster), adapter_value);

        if (ntasi_admac_bus_width_value(4u, Ren->Desc->channels, &bus_width) != NTASI_ADMAC_OK ||
            ntasi_admac_fifoctl_value(4u, &fifoctl) != NTASI_ADMAC_OK)
            return STATUS_INVALID_PARAMETER;
        AppleMcaWrite32(admac, ntasi_admac_reg_chan_ctl(ch), 0);
        AppleMcaWrite32(admac, ntasi_admac_reg_bus_width(ch), bus_width);
        AppleMcaWrite32(admac, ntasi_admac_reg_chan_fifoctl(ch), fifoctl);
        AppleMcaWrite32(admac, ntasi_admac_reg_chan_sram_carveout(ch), Ren->Carveout);
        AppleMcaWrite32(admac, ntasi_admac_reg_chan_intstatus(ch, NTASI_ADMAC_T6020_AUDIO_IRQ_IDX),
                        NTASI_ADMAC_STATUS_DESC_DONE | NTASI_ADMAC_STATUS_ERR);
        AppleMcaWrite32(admac, ntasi_admac_reg_chan_intmask(ch, NTASI_ADMAC_T6020_AUDIO_IRQ_IDX), 0);
        return STATUS_SUCCESS;
    }

    if (ntasi_mca_render_build_serdes_plan(Auth, Ren->Desc, plan,
                                           RTL_NUMBER_OF(plan), &count) !=
        NTASI_MCA_RENDER_OK) {
        return STATUS_ACCESS_DENIED;
    }
    for (i = 0; i < count; i++) {
        AppleMcaModify32(clusters, cl_off + plan[i].offset, plan[i].mask,
                         plan[i].value);
    }
    /* Match mca_fe_set_fmt(I2S | IB_IF): clear BCLK_POL and LSB_FIRST. */
    AppleMcaModify32(clusters,
                     cl_off + ntasi_mca_render_serdes_offset(Ren->Desc) +
                         NTASI_MCA_REG_TX_SERDES_CONF,
                     NTASI_MCA_SERDES_CONF_BCLK_POL |
                         NTASI_MCA_SERDES_CONF_LSB_FIRST,
                     0u);

    if (is_headphone) {
        if (Ren->Desc != &ntasi_mca_headphone_render ||
            ntasi_mca_dma_adapter_value(Ren->Desc->channels, Ren->Desc->sample_bits,
                                        &adapter_value) != NTASI_MCA_OK) {
            return STATUS_ACCESS_DENIED;
        }
        adapter_offset = ntasi_mca_dma_adapter_a_offset(Ren->Desc->cluster);
    } else if (ntasi_mca_render_dma_adapter_duplex(
            Ren->Desc, &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE],
            &adapter_offset, &adapter_value) != NTASI_MCA_RENDER_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    AppleMcaWrite32(sw, adapter_offset, adapter_value);

    if (ntasi_mca_render_build_admac_plan(Auth, Ren->Desc,
                                          NTASI_ADMAC_T6020_AUDIO_IRQ_IDX,
                                          Ren->Carveout, plan,
                                          RTL_NUMBER_OF(plan), &count) !=
        NTASI_MCA_RENDER_OK) {
        return STATUS_ACCESS_DENIED;
    }
    for (i = 0; i < count; i++) {
        AppleMcaWrite32(admac, plan[i].offset, plan[i].value);
    }

    return STATUS_SUCCESS;
}

NTSTATUS AppleMcaDmaStartRender(PNTASI_MCA_ADAPTER Adapter,
                                PNTASI_MCA_RENDER Ren,
                                struct ntasi_mca_render_auth Auth)
{
    BOOLEAN is_headphone = (Ren == &Adapter->HeadphoneRender);
    ntasi_mca_render_write plan[NTASI_MCA_RENDER_MAX_PLAN];
    ntasi_mca_render_write enable;
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    PVOID admac = Adapter->Mapped[NTASI_MCA_RES_ADMAC];
    ULONG cl_off;
    ULONG ch;
    size_t count = 0;
    size_t rst_after = 0;
    size_t settle_after = 0;
    size_t i;
    ULONG primed = 0;

    if (Ren == NULL || !Ren->Configured || clusters == NULL || admac == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if ((is_headphone || !Adapter->IsT8103) &&
        ntasi_mca_render_validate(Ren->Desc) != NTASI_MCA_RENDER_OK) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ch = Ren->Desc->admac_channel;
    if (ntasi_admac_chan_direction(ch) != NTASI_ADMAC_MEM_TO_DEV) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    cl_off = ntasi_mca_cluster_offset(Ren->Desc->cluster);

    if (Adapter->IsT8103 && !is_headphone) {
        ULONG unit = ntasi_mca_render_serdes_offset(Ren->Desc);
        ULONG conf = cl_off + unit + NTASI_MCA_REG_TX_SERDES_CONF;

        AppleMcaModify32(clusters, conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
                         NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_A << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
        AppleMcaModify32(clusters, conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
                         NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_B << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
        AppleMcaModify32(clusters, cl_off + unit + NTASI_MCA_REG_SERDES_STATUS,
                         NTASI_MCA_SERDES_STATUS_EN | NTASI_MCA_SERDES_STATUS_RST,
                         NTASI_MCA_SERDES_STATUS_RST);
        KeStallExecutionProcessor(NTASI_MCA_EARLY_TRIGGER_RST_DELAY_US);
        AppleMcaModify32(clusters, conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
                         NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_A << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
        AppleMcaModify32(clusters, conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
                         (Ren->Desc->cluster + 1u) << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
        KeStallExecutionProcessor(NTASI_MCA_EARLY_TRIGGER_SETTLE_US);
    } else {
        if (ntasi_mca_render_build_trigger_plan(Auth, Ren->Desc, plan,
                                                RTL_NUMBER_OF(plan), &count,
                                                &rst_after, &settle_after) !=
            NTASI_MCA_RENDER_OK) {
            return STATUS_ACCESS_DENIED;
        }
        for (i = 0; i < count; i++) {
            AppleMcaModify32(clusters, cl_off + plan[i].offset, plan[i].mask,
                             plan[i].value);
            if (i + 1u == rst_after) {
                KeStallExecutionProcessor(NTASI_MCA_EARLY_TRIGGER_RST_DELAY_US);
            }
            if (i + 1u == settle_after) {
                KeStallExecutionProcessor(NTASI_MCA_EARLY_TRIGGER_SETTLE_US);
            }
        }
    }

    AppleMcaWrite32(admac, ntasi_admac_reg_chan_ctl(ch),
                    NTASI_ADMAC_CHAN_CTL_RST_RINGS);
    AppleMcaWrite32(admac, ntasi_admac_reg_chan_ctl(ch), 0);

    ntasi_mca_ring_set_started(&Ren->Ring, true);
    for (;;) {
        ULONG ring_value = AppleMcaRead32(admac, ntasi_admac_reg_desc_ring(ch));
        uint64_t addr = 0;
        uint32_t words[4];
        size_t w;

        if (ntasi_mca_ring_submit(&Ren->Ring, ring_value, &addr, words) !=
            NTASI_MCA_DMA_OK) {
            break;
        }
        for (w = 0; w < 4u; w++) {
            AppleMcaWrite32(admac, ntasi_admac_reg_desc_write(ch), words[w]);
        }
        primed++;
    }

    if (primed == 0u) {
        ntasi_mca_ring_set_started(&Ren->Ring, false);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Ren->PeriodsQueued = primed;

    KeMemoryBarrier();
    AppleMcaWrite32(admac, ntasi_admac_reg_start_for(ch),
                    ntasi_admac_start_stop_bit(ch));

    if (Adapter->IsT8103 && !is_headphone) {
        static const ULONG t8103_ports[2] = {
            NTASI_MCA_T8103_SPEAKER_PORT_LEFT,
            NTASI_MCA_T8103_SPEAKER_PORT_RIGHT,
        };
        uint32_t data_sel = 0, clock_sel = 0;
        ULONG unit = ntasi_mca_render_serdes_offset(Ren->Desc);
        ULONG p;

        (VOID)ntasi_mca_port_data_sel_txa(Ren->Desc->cluster, &data_sel);
        (VOID)ntasi_mca_port_clock_sel(Ren->Desc->cluster, &clock_sel);
        for (p = 0; p < RTL_NUMBER_OF(t8103_ports); p++) {
            ULONG port_off = ntasi_mca_cluster_offset(t8103_ports[p]);
            AppleMcaWrite32(clusters, port_off + NTASI_MCA_REG_PORT_DATA_SEL, data_sel);
            AppleMcaModify32(clusters, port_off + NTASI_MCA_REG_PORT_CLOCK_SEL,
                             NTASI_MCA_PORT_CLOCK_SEL_MASK, clock_sel);
            AppleMcaModify32(clusters, port_off + NTASI_MCA_REG_PORT_ENABLES,
                             NTASI_MCA_PORT_ENABLES_CLOCKS, NTASI_MCA_PORT_ENABLES_CLOCKS);
        }
        AppleMcaModify32(clusters, cl_off + unit + NTASI_MCA_REG_SERDES_STATUS,
                         NTASI_MCA_SERDES_STATUS_EN, NTASI_MCA_SERDES_STATUS_EN);
    } else {
        if (ntasi_mca_render_build_port_clocks_plan(Auth, Ren->Desc, plan,
                                                    RTL_NUMBER_OF(plan), &count) !=
            NTASI_MCA_RENDER_OK) {
            AppleMcaWrite32(admac, ntasi_admac_reg_stop_for(ch),
                            ntasi_admac_start_stop_bit(ch));
            ntasi_mca_ring_set_started(&Ren->Ring, false);
            return STATUS_ACCESS_DENIED;
        }
        for (i = 0; i < count; i++) {
            AppleMcaModify32(clusters, cl_off + plan[i].offset, plan[i].mask,
                             plan[i].value);
        }
        if (!is_headphone &&
            NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT < Adapter->ClusterCount) {
            ULONG right_off =
                ntasi_mca_cluster_offset(NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT);
            for (i = 0; i < count; i++) {
                AppleMcaModify32(clusters, right_off + plan[i].offset, plan[i].mask,
                                 plan[i].value);
            }
        }

        if (ntasi_mca_render_serdes_enable(Auth, Ren->Desc, &enable) !=
            NTASI_MCA_RENDER_OK) {
            WdfSpinLockAcquire(Adapter->CaptureLock);
            AppleMcaDmaStopRenderStream(Adapter, Ren);
            WdfSpinLockRelease(Adapter->CaptureLock);
            return STATUS_ACCESS_DENIED;
        }
        AppleMcaModify32(clusters, cl_off + enable.offset, enable.mask, enable.value);
    }

    KeMemoryBarrier();
    Ren->Running = TRUE;
    if (!is_headphone) {
        Adapter->Telemetry.RenderRunning = TRUE;
    }
    return STATUS_SUCCESS;
}

/*
 * The only caller of ntasi_mca_render_build_port_connect(). In phase 1
 * this function can reach only the fixed J316s cluster-2 headphone pins.
 */
NTSTATUS AppleMcaDmaConnectRenderPortT8103(PNTASI_MCA_ADAPTER Adapter)
{
#if defined(NTASI_J313_ATSP_AUDIBLE)
    PNTASI_MCA_RENDER ren = &Adapter->Render;
    PVOID clusters;
    ntasi_mca_render_write port_bit;
    NTSTATUS status = STATUS_ACCESS_DENIED;

    WdfSpinLockAcquire(Adapter->CaptureLock);
    WdfSpinLockAcquire(Adapter->HwLock);
    clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    if (!ren->Running || !Adapter->AcxRenderStreamRunning || ren->Desc == NULL || clusters == NULL) {
        status = STATUS_DEVICE_NOT_READY;
    } else if (Adapter->IsT8103 && Adapter->HardwareReady && Adapter->RenderPermitted &&
               Adapter->Atsp.initialised && !Adapter->Safety.tripped &&
               ntasi_sgv2_audible_permitted(&Adapter->Sgv2, AppleMcaSafetyNow())) {
        ntasi_mca_render_build_port_disable(ren->Desc, &port_bit);
        AppleMcaModify32(clusters,
                         ntasi_mca_cluster_offset(NTASI_MCA_T8103_SPEAKER_PORT_LEFT) +
                             port_bit.offset,
                         port_bit.mask, port_bit.mask);
        AppleMcaModify32(clusters,
                         ntasi_mca_cluster_offset(NTASI_MCA_T8103_SPEAKER_PORT_RIGHT) +
                             port_bit.offset,
                         port_bit.mask, port_bit.mask);
        Adapter->Telemetry.RenderPortConnected = TRUE;
        status = STATUS_SUCCESS;
    }
    WdfSpinLockRelease(Adapter->HwLock);
    WdfSpinLockRelease(Adapter->CaptureLock);
    return status;
#else
    UNREFERENCED_PARAMETER(Adapter);
    return STATUS_NOT_SUPPORTED;
#endif
}

/* Caller holds HwLock, shared with grant revocation and port publication. */
VOID AppleMcaDmaDisconnectRenderPortT8103(PNTASI_MCA_ADAPTER Adapter)
{
    PNTASI_MCA_RENDER ren = &Adapter->Render;
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    ntasi_mca_render_write port_bit;

    if (!Adapter->IsT8103 || !Adapter->Telemetry.RenderPortConnected || clusters == NULL ||
        ren->Desc == NULL) {
        Adapter->Telemetry.RenderPortConnected = FALSE;
        return;
    }
    ntasi_mca_render_build_port_disable(ren->Desc, &port_bit);
    AppleMcaModify32(clusters,
                     ntasi_mca_cluster_offset(NTASI_MCA_T8103_SPEAKER_PORT_LEFT) +
                         port_bit.offset,
                     port_bit.mask, 0u);
    AppleMcaModify32(clusters,
                     ntasi_mca_cluster_offset(NTASI_MCA_T8103_SPEAKER_PORT_RIGHT) +
                         port_bit.offset,
                     port_bit.mask, 0u);
    Adapter->Telemetry.RenderPortConnected = FALSE;
}

NTSTATUS AppleMcaDmaConnectRenderPort(PNTASI_MCA_ADAPTER Adapter,
                                      PNTASI_MCA_RENDER Ren,
                                      struct ntasi_mca_render_auth Auth)
{
    BOOLEAN is_headphone = (Ren == &Adapter->HeadphoneRender);
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    ntasi_mca_render_write connect;
    ULONG offset;

    if (Ren == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
#if defined(NTASI_J313_ATSP_AUDIBLE)
    if (!is_headphone && Adapter->IsT8103) {
        UNREFERENCED_PARAMETER(Auth);
        return AppleMcaDmaConnectRenderPortT8103(Adapter);
    }
#endif
    if (is_headphone) {
        if (Ren->Desc != &ntasi_mca_headphone_render ||
            !AppleMcaHeadphoneRouteSafe(Adapter)) {
            return STATUS_ACCESS_DENIED;
        }
    }
#if NTASI_MCA_RENDER_PHASE < NTASI_MCA_RENDER_PHASE_AUDIBLE
    else {
        return STATUS_NOT_SUPPORTED;
    }
#endif
    if (!Ren->Running || clusters == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (ntasi_mca_render_build_port_connect(Auth, Ren->Desc, &connect) !=
        NTASI_MCA_RENDER_OK) {
        return STATUS_ACCESS_DENIED;
    }

    offset = ntasi_mca_cluster_offset(Ren->Desc->cluster) + connect.offset;
    AppleMcaModify32(clusters, offset, connect.mask, connect.value);
    if (is_headphone) {
        if ((AppleMcaRead32(clusters, offset) & connect.mask) != connect.value) {
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        Adapter->HeadphonePortConnected = TRUE;
        if (Adapter->J316s) {
            Adapter->Telemetry.RenderPortConnected = TRUE;
        }
        return STATUS_SUCCESS;
    }
    if (!Adapter->IsT8103 &&
        NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT < Adapter->ClusterCount) {
        AppleMcaModify32(
            clusters,
            ntasi_mca_cluster_offset(NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT) +
                connect.offset,
            connect.mask, connect.value);
    }
    Adapter->Telemetry.RenderPortConnected = TRUE;
    return STATUS_SUCCESS;
}

VOID AppleMcaDmaStopRenderStream(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_RENDER Ren)
{
    BOOLEAN is_headphone = (Ren == &Adapter->HeadphoneRender);
    ntasi_mca_render_write disable;
    PVOID clusters = Adapter->Mapped[NTASI_MCA_RES_MCA_CLUSTERS];
    PVOID admac = Adapter->Mapped[NTASI_MCA_RES_ADMAC];
    ULONG cl_off;
    ULONG ch;

    if (Ren == NULL || !Ren->Configured || Ren->Desc == NULL) {
        return;
    }
    ch = Ren->Desc->admac_channel;
    cl_off = ntasi_mca_cluster_offset(Ren->Desc->cluster);

    if (clusters != NULL && (!is_headphone || Adapter->JackClusterPowered)) {
        if (!is_headphone && Adapter->IsT8103) {
            WdfSpinLockAcquire(Adapter->HwLock);
            AppleMcaDmaDisconnectRenderPortT8103(Adapter);
            WdfSpinLockRelease(Adapter->HwLock);
        } else {
            ntasi_mca_render_build_port_disable(Ren->Desc, &disable);
            AppleMcaModify32(clusters, cl_off + disable.offset, disable.mask,
                             disable.value);
            if (!is_headphone &&
                NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT < Adapter->ClusterCount) {
                AppleMcaModify32(
                    clusters,
                    ntasi_mca_cluster_offset(NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT) +
                        disable.offset,
                    disable.mask, disable.value);
            }
            if (is_headphone) {
                Adapter->HeadphonePortConnected = FALSE;
                if (Adapter->J316s) {
                    Adapter->Telemetry.RenderPortConnected = FALSE;
                }
            } else {
                Adapter->Telemetry.RenderPortConnected = FALSE;
            }
        }

        ntasi_mca_render_serdes_disable(Ren->Desc, &disable);
        AppleMcaModify32(clusters, cl_off + disable.offset, disable.mask,
                         disable.value);
    } else if (is_headphone) {
        Adapter->HeadphonePortConnected = FALSE;
        if (Adapter->J316s) {
            Adapter->Telemetry.RenderPortConnected = FALSE;
        }
    }
    if (admac != NULL) {
        AppleMcaWrite32(admac, ntasi_admac_reg_stop_for(ch),
                        ntasi_admac_start_stop_bit(ch));
        AppleMcaWrite32(admac, ntasi_admac_reg_chan_ctl(ch),
                        NTASI_ADMAC_CHAN_CTL_RST_RINGS);
        AppleMcaWrite32(admac, ntasi_admac_reg_chan_ctl(ch), 0);
    }

    ntasi_mca_ring_set_started(&Ren->Ring, false);
    Ren->Running = FALSE;
    if (!is_headphone) {
        Adapter->Telemetry.RenderRunning = FALSE;
    }
}

VOID AppleMcaDmaStopRender(PNTASI_MCA_ADAPTER Adapter)
{
    AppleMcaDmaStopRenderStream(Adapter, &Adapter->Render);
}

VOID AppleMcaDmaReleaseRender(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_RENDER Ren)
{
    BOOLEAN is_headphone = (Ren == &Adapter->HeadphoneRender);
    ULONG64 iova;
    ULONG length;
    ULONG carveout;

    if (Ren == NULL) {
        return;
    }

    if (Adapter->DmaResourceLock != NULL) {
        WdfWaitLockAcquire(Adapter->DmaResourceLock, NULL);
    }

    WdfSpinLockAcquire(Adapter->CaptureLock);
    iova = Ren->BufferIova;
    length = Ren->BufferLength;
    carveout = Ren->Carveout;

    Ren->Desc = NULL;
    Ren->BufferVa = NULL;
    Ren->BufferIova = 0;
    Ren->BufferLength = 0;
    Ren->Carveout = 0;
    Ren->Configured = FALSE;
    WdfSpinLockRelease(Adapter->CaptureLock);

    if (length != 0u) {
        if (!Adapter->IsT8103 && Adapter->DartInstalled) {
            (VOID)ntasi_dart_runtime_unmap(&Adapter->Dart, iova, length);
            KeMemoryBarrier();
            (VOID)AppleMcaDartFlush(Adapter);
        }
        ntasi_admac_free_carveout(carveout, &Adapter->AdmacTxCarveoutBitmap);
    }
    if (!is_headphone) {
        Adapter->Telemetry.RenderIova = 0;
    }

    if (Adapter->DmaResourceLock != NULL) {
        WdfWaitLockRelease(Adapter->DmaResourceLock);
    }
}

ULONG AppleMcaDmaReclaimRender(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_RENDER Ren,
                               ULONG64 *OutFirstOffset)
{
    BOOLEAN is_headphone = (Ren == &Adapter->HeadphoneRender);
    PVOID admac = Adapter->Mapped[NTASI_MCA_RES_ADMAC];
    ULONG ch;
    ULONG reports = 0;
    uint64_t first = 0;

    if (OutFirstOffset != NULL) {
        *OutFirstOffset = 0;
    }
    if (Ren == NULL || !Ren->Running || admac == NULL || Ren->Ring.faulted) {
        return 0;
    }
    ch = Ren->Desc->admac_channel;

    while (reports < NTASI_ADMAC_RING_DEPTH) {
        ULONG report_ring = AppleMcaRead32(admac, ntasi_admac_reg_report_ring(ch));
        ULONG w;

        if ((report_ring & NTASI_ADMAC_RING_EMPTY) != 0u) {
            break;
        }
        for (w = 0; w < 4u; w++) {
            (VOID)AppleMcaRead32(admac, ntasi_admac_reg_report_read(ch));
        }
        reports++;
    }

    {
        ULONG desc_ring = AppleMcaRead32(admac, ntasi_admac_reg_desc_ring(ch));
        ULONG report_ring = AppleMcaRead32(admac, ntasi_admac_reg_report_ring(ch));

        if ((desc_ring & NTASI_ADMAC_RING_ERR) != 0u) {
            AppleMcaWrite32(admac, ntasi_admac_reg_desc_ring(ch), NTASI_ADMAC_RING_ERR);
            ntasi_mca_ring_fault(&Ren->Ring);
        }
        if ((report_ring & NTASI_ADMAC_RING_ERR) != 0u) {
            AppleMcaWrite32(admac, ntasi_admac_reg_report_ring(ch),
                            NTASI_ADMAC_RING_ERR);
            ntasi_mca_ring_fault(&Ren->Ring);
        }
    }

    if (reports == 0u || Ren->Ring.faulted) {
        return 0;
    }
    if (ntasi_mca_ring_reclaim(&Ren->Ring, reports, &first) != NTASI_MCA_DMA_OK) {
        return 0;
    }

    if (!is_headphone || Adapter->J316s) {
        Adapter->Telemetry.RenderPeriodsDone = Ren->Ring.periods_done;
    }
    if (OutFirstOffset != NULL) {
        *OutFirstOffset = first;
    }
    return reports;
}

/*
 * Reserve the next TX descriptor slot, fill THAT exact slot in memory before
 * publishing it to ADMAC, then write the 4 descriptor words.
 */
NTSTATUS AppleMcaDmaQueueRenderPeriod(PNTASI_MCA_ADAPTER Adapter, PNTASI_MCA_RENDER Ren)
{
    PVOID admac = Adapter->Mapped[NTASI_MCA_RES_ADMAC];
    ULONG ch;
    ULONG ring_value;
    uint64_t addr = 0;
    uint32_t words[4];
    size_t w;

    if (Ren == NULL || !Ren->Running || admac == NULL || Ren->Ring.faulted) {
        return STATUS_DEVICE_NOT_READY;
    }
    ch = Ren->Desc->admac_channel;

    ring_value = AppleMcaRead32(admac, ntasi_admac_reg_desc_ring(ch));
    if (ntasi_mca_ring_submit(&Ren->Ring, ring_value, &addr, words) !=
        NTASI_MCA_DMA_OK) {
        return STATUS_DEVICE_BUSY;
    }

    AppleMcaRenderFillPeriodLocked(Adapter, Ren, addr - Ren->Ring.cfg.iova_base);
    if (Ren->Ring.faulted) {
        return STATUS_DEVICE_NOT_READY;
    }
    KeMemoryBarrier();
    for (w = 0; w < 4u; w++) {
        AppleMcaWrite32(admac, ntasi_admac_reg_desc_write(ch), words[w]);
    }
    Ren->PeriodsQueued++;
    return STATUS_SUCCESS;
}
