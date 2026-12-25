/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- DxgkDdiQueryAdapterInfo.
 *
 * This file is where the driver tells dxgkrnl what kind of GPU it is, and it
 * is where CONTRACT.md SS4 stops being a document and becomes a number. Every
 * value below has a citation, either into the pinned WDK or into the AGX
 * hardware description.
 *
 * PROOF LEVEL: compiles against the pinned WDK; never executed.
 */

#include "AppleAgxWddm.h"
#include "agxw_agx3_boot.h"
#include "agxw_scheduler_notification.h"

static uint32_t AgxwDiagRead32(_In_ volatile LONG *Value)
{
    return (uint32_t)InterlockedCompareExchange(Value, 0, 0);
}

_Static_assert(sizeof(DXGK_64_BIT_ONLY_CAPS) == sizeof(UINT32),
               "pinned WDK 64-bit-only caps ABI drift");
_Static_assert(sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION) == sizeof(UINT32),
               "pinned WDDM 2.0 display caps extension ABI drift");

/* GetPhysicalAdapterCapsSizeFromInterfaceVersion excludes the C structure's
 * trailing alignment padding.  On ARM64 the fields through Flags occupy 20
 * bytes although sizeof(DXGK_PHYSICALADAPTERCAPS) is larger.  The live 26200
 * WDDM-2.0 query supplied that exact 20-byte wire prefix.
 *
 * WDDM 2.1 appends VPRPagingNode, so a 2.1 OS sends 24 bytes instead.  This
 * stays the MINIMUM the handler will accept rather than becoming 24: the extra
 * field is only meaningful to a driver that reports
 * DXGK_PHYSICALADAPTERFLAGS::VPRPagingContextRequired, which this one does
 * not, and the handler zero-fills exactly OutputDataSize -- so a shorter
 * buffer is served correctly and a longer one leaves VPRPagingNode at 0,
 * naming the single execution node this part has. */
#define AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES                         \
    ((ULONG)(FIELD_OFFSET(DXGK_PHYSICALADAPTERCAPS, Flags) +            \
             sizeof(DXGK_PHYSICALADAPTERFLAGS)))
_Static_assert(AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES == 20u,
               "WDDM 2.0 physical-adapter caps wire ABI drift");

/* Performance QAI values 24-27 were added after the WDDM 2.0 interface this
 * driver deliberately compiles against, so the pinned WDK hides their kernel
 * output types behind a newer DXGKDDI_INTERFACE_VERSION. Windows 26200 still
 * sends the interval queries to a WDDM 2.0 render adapter during admission.
 * Keep the stable wire prefixes local instead of raising the callback-table
 * version merely to name later telemetry structures. */
struct agxw_node_perfdata_wire {
    ULONGLONG Frequency;
    ULONGLONG MaxFrequency;
    ULONGLONG MaxFrequencyOC;
    ULONG Voltage;
    ULONG VoltageMax;
    ULONG VoltageMaxOC;
};

struct agxw_adapter_perfdata_wire {
    ULONGLONG MemoryFrequency;
    ULONGLONG MaxMemoryFrequency;
    ULONGLONG MaxMemoryFrequencyOC;
    ULONGLONG MemoryBandwidth;
    ULONGLONG PCIEBandwidth;
    ULONG FanRPM;
    ULONG Power;
    ULONG Temperature;
    UCHAR PowerStateOverride;
};

struct agxw_adapter_perfdata_caps_wire {
    ULONGLONG MaxMemoryBandwidth;
    ULONGLONG MaxPCIEBandwidth;
    ULONG MaxFanRPM;
    ULONG TemperatureMax;
    ULONG TemperatureWarning;
};

#define AGXW_QAI_NODEPERFDATA UINT32_C(24)
#define AGXW_QAI_ADAPTERPERFDATA UINT32_C(25)
#define AGXW_QAI_ADAPTERPERFDATA_CAPS UINT32_C(26)
#define AGXW_QAI_GPUVERSION UINT32_C(27)

_Static_assert(sizeof(struct agxw_node_perfdata_wire) == 40u,
               "node performance wire ABI drift");
_Static_assert(sizeof(struct agxw_adapter_perfdata_wire) == 56u,
               "adapter performance wire ABI drift");
_Static_assert(sizeof(struct agxw_adapter_perfdata_caps_wire) == 32u,
               "adapter performance caps wire ABI drift");

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_DRIVERCAPS
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryDriverCaps(PAGXW_ADAPTER Adapter,
                                    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_DRIVERCAPS *caps;

    if (Query->pOutputData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Query->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    caps = (DXGK_DRIVERCAPS *)Query->pOutputData;
    /* The running OS can append fields beyond the WDDM 2.1 prefix this driver
     * compiled.  Clear the complete caller-owned output, as the working UTM
     * miniport does, so unknown/reserved tail bits cannot fail AddAdapter
     * validation. */
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* AGX addresses system memory through the UAT; there is no bounce
     * requirement below any particular physical address. */
    caps->HighestAcceptableAddress.QuadPart = -1;

    /*
     * Live 0.1.18/0.1.19 A/B evidence on the target OS settles the otherwise
     * contradictory documentation: this field must report the model that
     * matches the registered callback table, not a lower "safe" one.  Zero
     * stopped admission immediately after DRIVERCAPS; 0x2000 advanced through
     * physical-adapter and 64-bit caps while the table was WDDM 2.0.
     *
     * The table is now WDDM 2.1 (AGXW_DDI_INTERFACE_VERSION 0x6003, see
     * AppleAgxWddm.h), so this has to move with it: DXGK_WDDMDEVICECAPS
     * documents WDDMVersion as "same value as DXGK_DRIVERCAPS::WDDMVersion",
     * and dxgkrnl cross-checks the model against DRIVER_INITIALIZATION_DATA::
     * Version.  Reporting 0x2000 from a 0x6003 table is the same class of
     * mismatch that produced STATUS_REVISION_MISMATCH when the two last
     * disagreed in the other direction.
     */
    caps->WDDMVersion = DXGKDDI_WDDMv2_4;

    /* --- memory management: the load-bearing block --- */
    caps->MemoryManagementCaps.VirtualAddressingSupported = 1;
    caps->MemoryManagementCaps.GpuMmuSupported = 1;
    caps->MemoryManagementCaps.IoMmuSupported = 0;
    /* The standard shared primary is mapped through our aperture without an
     * alternate CPU VA.  WDDM recommends a section-backed primary for exactly
     * this shape; the display handoff resolves the actual scanout pages from
     * the allocation-owned aperture ledger rather than conflating VidMm's
     * section backing segment with the hardware aperture segment. */
    caps->MemoryManagementCaps.SectionBackedPrimary = 1;
    /* Direct-scanout DEFAULT resources are GPU/DCP-only. Standard shared/GDI
     * primaries remain CPU-visible, but WDDM must permit this explicit class
     * to reject Lock instead of manufacturing a second stale CPU domain. */
    caps->MemoryManagementCaps.NonCpuVisiblePrimary = 1;
    /* Shared resources are used by Vulkan/DXGI interop even though display
     * and render now live on this same physical adapter. */
    caps->MemoryManagementCaps.CrossAdapterResource = 1;
    caps->MemoryManagementCaps.PagingNode = AGXW_NODE_3D;

    /* This WDDM 2.0 GPUVA driver does not use dxgkrnl's single internal-VA
     * reservation.  Kernel/shared UAT carve-outs are enforced by the driver's
     * own VA validator and root-table construction; reporting that private
     * reservation here caused VidMm to validate it as an OS-owned range. */
    caps->InternalGpuVirtualAddressRangeStart = 0u;
    caps->InternalGpuVirtualAddressRangeEnd = 0u;

    /* --- engine topology: 3D/Compute (0), Video Decode (1), Video Encode (2),
     *     Copy (3), Video Processing (4) --- */
    caps->GpuEngineTopology.NbAsymetricProcessingNodes = AGXW_NODE_COUNT;

#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    /* Publish the one DCP cursor format only when its transport satisfies the
     * independent legacy-pointer contract. */
    if (AppleDisplayLibraryHardwareCursorReady(&Adapter->Display)) {
        caps->MaxPointerWidth = ASI_DISP_CURSOR_MAX_WIDTH;
        caps->MaxPointerHeight = ASI_DISP_CURSOR_MAX_HEIGHT;
        caps->PointerCaps.Monochrome = 1;
        caps->PointerCaps.Color = 1;
        caps->PointerCaps.MaskedColor = 1;
    }
#endif
    caps->MaxOverlays = 1;
    caps->MaxOverlayPlanes = 1;
    caps->SupportNonVGA = TRUE; /* there is no VGA on this platform, ever */
    caps->SupportSmoothRotation = FALSE;
    /* DirectFlip means DWM's own composition surface may become scanout.
     * Reporting FALSE while FlipCaps.FlipIndependent is TRUE is
     * self-contradictory (FlipIndependent is a DirectFlip refinement: "MMIO
     * flip to redirected surfaces bypassing DWM Present"), and DXGI resolves
     * the contradiction by refusing a flip-model composition target for this
     * adapter entirely -- the decision is made from these caps via
     * D3DKMTQueryAdapterInfo, BEFORE any UMD entry point is called, which is
     * why nothing in the user-mode driver ever reported an error.  Measured
     * 0.1.355: DWM built "3 back buffers (pPrimaryDesc==NULL) + 1 separate
     * primary + SetDisplayMode" -- the legacy blt-model fullscreen shape --
     * then tore it down ~0.75x/s forever, pfnRotateResourceIdentities was
     * never called once, and dxgkrnl held the source hidden
     * (SetVidPnSourceVisibility on x1 / off x176, source_visible=0).
     * DxgkDdiSetVidPnSourceAddress already flips an arbitrary allocation to
     * DCP, which is all DirectFlip requires. */
    caps->SupportDirectFlip = TRUE;
    /* One plane, and it is DWM's own primary. Without this DWM will not offer
     * a flip-model composition target at all and every present arrives as a
     * blt. See the MPO block in AppleAgxWddmDisplay.c for the exact
     * configuration this driver accepts. */
    /* MEASURED 0.1.590 -> EXPERIMENT 0.1.591: claimed FALSE for now.
     *
     * This driver reports DXGKDDI_INTERFACE_VERSION 0x6003 (WDDM 2.1), so
     * dxgkrnl only reads DRIVER_INITIALIZATION_DATA up to the 2.1 boundary.
     * The MPO entry points it can see there are
     * DxgkDdiCheckMultiPlaneOverlaySupport (dispmprt.h:168) and
     * DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay (:144) -- and this
     * driver leaves BOTH null, registering only the ...Support2/...Overlay2
     * (2.2, :190/:193) and ...Support3/...Overlay3 (2.5+, :204/:205) variants
     * that a 2.1 dxgkrnl never reads.
     *
     * So SupportMultiPlaneOverlay = TRUE was the same kind of self-
     * contradiction this file already documents for SupportDirectFlip: the cap
     * claims MPO while every MPO handler reachable at the reported DDI version
     * is null. Measured on 0.1.590 with a live desktop: mpo_check_count 0 (the
     * 2.1 CheckMultiPlaneOverlaySupport is never called because it is null),
     * FLIP_PRESENT entry 0 and CDD_PRESENT entry 0 -- no present of ANY kind
     * reached the driver, from DWM or from a plain D3D11 flip-model app, while
     * render submission stayed healthy (397 DDI submissions, 11085 scheduler
     * DPCs) and the source was visible (on 1 / off 0).
     *
     * Claiming FALSE removes the contradiction and should make DWM fall back
     * to a present path this driver does implement. If presents start
     * arriving, the real fix is to implement the two 2.1 MPO DDIs (or uplift
     * the reported DDI version so the *2 handlers become reachable) rather
     * than to leave this FALSE. */
    /* REVERTED to TRUE in 0.1.592. Setting this FALSE in 0.1.591 was an
     * experiment to remove a suspected caps contradiction (we report DDI 2.1
     * but register only the Support2 and Support3 MPO entry points, leaving
     * the two 2.1 ones
     * null). MEASURED: it changed NOTHING -- mpo_check_count, FLIP_PRESENT
     * entry and CDD_PRESENT entry were byte-identical before and after, so the
     * cap was not the gate. It also correlated with instability (a 0xC8
     * IRQL_UNEXPECTED_VALUE and a boot that never reached ssh), where 0.1.590
     * booted reliably. An unjustified change that buys nothing does not stay. */
    caps->SupportMultiPlaneOverlay = TRUE;
    /* The DCP request runs on the PASSIVE flip worker and completes at the
     * panel latch, so it is VSync-only—not an MMIO-immediate MPO engine.
     * Keep one MPO present outstanding until PresentId/type-10 retirement is
     * live-proven; the eight software slots are buffering, not proof that
     * dxgkrnl may safely run eight unretired MPO flips ahead.
     *
     * CursorScaledWithMultiPlaneOverlayPlane0 stays FALSE: the cursor is drawn
     * by software into the primary, so no hardware cursor is scaled with the
     * plane.  HybridAcpiChainingRequired stays FALSE for the same reason
     * HybridDiscrete/HybridIntegrated do -- there is one adapter. */
    caps->SupportMultiPlaneOverlayImmediateFlip = FALSE;
    caps->MaxQueuedMultiPlaneOverlayFlipVSync = 1;

    /* DXGK_PRESENTATIONCAPS dimensions are 2^(shift + 11).  Leaving this
     * structure zero advertised a 2048x2048 ceiling, smaller than the native
     * 3024x1964 panel, and let DWM size its primary around that false limit.
     * Four-byte pitch alignment is the documented minimum.  The internal GDI
     * Present path implements CDD's bounded shadow-to-primary BLT/ColorFill
     * contract.  It deliberately rejects source==destination operations, so
     * publish that limitation with the CDD/DWM interop capability. */
    caps->PresentationCaps.AlignmentShift = 2;
    caps->PresentationCaps.MaxTextureWidthShift = 1;
    caps->PresentationCaps.MaxTextureHeightShift = 1;
    /* NoScreenToScreenBlt says "this driver cannot blt primary->primary".
     * That is true of the internal GDI path, but DXGI reads it as a statement
     * about the blt PRESENT path as a whole.  DXGI already declines flip-model
     * for this adapter (measured 0.1.377: DWM's swapchain comes back
     * bind=0xa8 with pPrimaryDesc on the primary only -- the blt-model shape),
     * so advertising "no blt" on top of that leaves the compositor with no
     * present path at all, which is exactly what the counters show:
     * Present=0, Blt=0, Rotate=0 while DWM rebuilds the swapchain forever.
     * The offscreen->primary blt a present actually needs is not
     * screen-to-screen, and AgxwExecuteCddPresent services it. */
    caps->PresentationCaps.NoScreenToScreenBlt = 0;
    caps->PresentationCaps.DriverSupportsCddDwmInterop = 1;
    /* AGX user UAT leaves use Asahi's non-snooping AttrIndex-2 memory class.
     * The CPU and GPU share physical pages, but not a coherent cache domain.
     * Advertising coherent aperture memory lets VidMm legitimately omit the
     * cache ownership transition requested by D3DKMTInvalidateCache. */
    caps->PresentationCaps.NoCacheCoherentApertureMemory = 1;

    /*
     * dxgkrnl 26200 requires bit 1 of FlipCaps for every WDDM >= 2.0
     * render core unless the adapter is MCDM.  This is the MMIO-vsync
     * scheduling contract used by Microsoft's render-only sample and the
     * working UTM/Neptune miniport; it does not claim a scanout source,
     * DirectFlip, or a VidPN topology.
     */
    caps->FlipCaps.FlipOnVSyncMmIo = TRUE;
    /* Advertise the depth this driver can actually service.  A retained
     * pending surface is latched at the next synthesized VSync, and the flip
     * queue holds AGXW_DISPLAY_FLIP_SLOT_COUNT (8) reservations -- claiming 1
     * under-reported that by 8x.  A depth of 1 tells the runtime only a single
     * composition flip may ever be outstanding, which is not enough for DWM's
     * 3-buffer flip-model swapchain: measured 0.1.353, DWM built a swapchain
     * (3 back buffers + 1 primary), called SetDisplayMode successfully, then
     * discarded and rebuilt it ~0.75x/s forever without ever presenting, and
     * pfnRotateResourceIdentities -- which the runtime calls only for a
     * flip-model swapchain -- was never called once.  Keep a margin below the
     * 8 physical slots so a deferred/occluded flip always has room. */
    caps->MaxQueuedFlipOnVSync = 3;
    /* With one source/child dxgkrnl creates a display core and applies the
     * full-WDDM >=1.3 validator.  Independent flip is mandatory there (and
     * is set by Microsoft's full render sample); the former render-only FDO
     * skipped that branch because it had no display core. */
    caps->FlipCaps.FlipIndependent = TRUE;
    /* FlipIndependent alone says "this driver CAN flip a redirected surface
     * without a DWM Present"; DdiPresentForIFlip is what actually makes
     * dxgkrnl ROUTE that present to DxgkDdiPresent.  Claiming the first
     * without the second is why the flip DDI has never been entered once --
     * measured FLIP_PRESENT entry=0 on every boot while DWM built the
     * blt-model swapchain shape instead (3 back buffers with
     * pPrimaryDesc==NULL plus a separate primary, and
     * pfnRotateResourceIdentities never called).  The flip path exists and is
     * fully instrumented (AGXW_FLIP_REJECT_*); it has simply never been asked.
     *
     * FlipImmediateMmIo is the same statement for the non-VSync case:
     * DxgkDdiSetVidPnSourceAddress already programs DCP by MMIO the moment it
     * is called, which IS an immediate MMIO flip. */
    caps->FlipCaps.DdiPresentForIFlip = TRUE;
    caps->FlipCaps.FlipImmediateMmIo = FALSE;

    /* One NTAS0024 FDO owns AGX render/compute and the DCP panel. It is not a
     * hybrid pair and must not trigger dList selection or cross-adapter DWM. */
    caps->HybridDiscrete = FALSE;
    caps->HybridIntegrated = FALSE;

    /* --- scheduling and TDR --- */
    /* This driver creates and consumes real context handles, so it remains
     * multi-engine aware. It cannot stop current AGX work or prevent pending
     * firmware queue entries from running. Its PreemptCommand DDI can only
     * report natural completion after the whole queue drains. Advertising the
     * Windows 8 preemption model made dxgkrnl issue mandatory preempts that
     * this implementation could not finish before TDR. Select the Windows 7
     * scheduler policy until AGX has a real stop or cancel operation. This is
     * consistent with the two NONE granularities below. */
    caps->SchedulingCaps.MultiEngineAware = 1;
    caps->SchedulingCaps.PreemptionAware = 0;
    /* Per-engine TDR is claimed only when ResetEngine actually resets an
     * engine. It does not yet (Stage 5), so claiming it would be a lie that
     * costs a whole-adapter reset the first time a job hangs. */
    caps->SupportPerEngineTDR = FALSE;
    caps->PreemptionCaps.GraphicsPreemptionGranularity =
        D3DKMDT_GRAPHICS_PREEMPTION_NONE;
    caps->PreemptionCaps.ComputePreemptionGranularity =
        D3DKMDT_COMPUTE_PREEMPTION_NONE;

    caps->SupportSurpriseRemoval = FALSE;
    caps->SupportRuntimePowerManagement = FALSE;

    /* Every allocation is system memory behind the UAT.  This is the bounded
     * software-aperture commit budget, not a claim of dedicated VRAM. */
    caps->ApertureSegmentCommitLimit = (SIZE_T)Adapter->ApertureSegmentSize;

    /* G17 render-only (checkpoint 2) reports the same caps as G14. 0.19.3.0
     * zeroed the scanout caps in G17 mode, guessing at boot 80's
     * StartAdapter_PostDeviceIsRenderOnly; that refusal was the Display class
     * (fixed by class System, 0.19.4.0), and the zeroed FlipCaps then failed
     * ADAPTER_RENDER creation (boots 84/86, ETW: "WDDM version 2.0 or higher
     * but does not support FlipOnVSyncMmIo cap", STATUS_INVALID_PARAMETER at
     * StartAdapter_AddAdapterFailed). FlipOnVSyncMmIo is required above. */
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_GPUMMUCAPS -- the AGX UAT, described to VidMm
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryGpuMmuCaps(PAGXW_ADAPTER Adapter, const DXGKARG_QUERYADAPTERINFO *Query)
{
    /* Reaching here at all is half the answer the caps probe exists to get:
     * dxgkrnl only asks for GPUMMUCAPS when it is considering the GpuMmu path. */
    DXGK_GPUMMUCAPS *mmu;

    if (Query->OutputDataSize < sizeof(DXGK_GPUMMUCAPS)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    mmu = (DXGK_GPUMMUCAPS *)Query->pOutputData;
    RtlZeroMemory(mmu, sizeof(*mmu));

    /* MEASURED, Asahi pgtable.rs:39,47-63 and agx_uat.h:68 -- a 3-level
     * ARMv8-style walk over 16 KiB pages with a 39-bit input address size. */
    mmu->VirtualAddressBitCount = AGXW_VA_BITS;
    mmu->PageTableLevelCount = AGXW_PAGE_TABLE_LEVELS;
    /* A WDDM 64 KiB leaf covers the same 32 MiB VA span as the 4 KiB leaf
     * with one sixteenth as many logical entries. Both are materialized into
     * the same 16 KiB AGX hardware table: every 64 KiB entry expands to four
     * native 16 KiB UAT PTEs. */
    mmu->LeafPageTableSizeFor64KPagesInBytes = (UINT)AGXW_PAGE_SIZE;

    /* We write PTEs with the CPU: the UAT lives in a firmware-shared carveout
     * that AppleAgxGpu already maps and journals writes into (uat.c). */
    mmu->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;

    /* UAT AP bits give read-only; UXN/PXN give no-execute. */
    mmu->ReadOnlyMemorySupported = 1;
    mmu->NoExecuteMemorySupported = 1;
    /* User mappings are always encoded with the non-snooping AttrIndex-2
     * class.  UMDs must publish CPU writes and acquire GPU writes explicitly
     * through D3DKMTInvalidateCache. */
    mmu->CacheCoherentMemorySupported = 0;

    /* We own TLB invalidation: TLBI ASIDE1OS + DSB SY, per ASID. The existing
     * driver's build gate disassembles uat.obj and fails if those two
     * instructions are absent, which is the level of seriousness this warrants. */
    mmu->ExplicitPageTableInvalidation = 1;

    /* Not in v0.1. Large pages and dual PTEs are optimisations, and claiming an
     * optimisation we have not implemented corrupts mappings rather than
     * merely being slow. */
    mmu->LargePageSupported = 0;
    mmu->DualPteSupported = 0;
    mmu->ZeroInPteSupported = 0;
    mmu->PageTableUpdateRequireAddressSpaceIdle = 0;
    AgxwProfileMmuCaps(Adapter, mmu);

    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_PAGETABLELEVELDESC
 *
 * Level 0 is expressed in VidMm's fixed 4 KiB PTE units. Its logical 13 index
 * bits therefore include the two subpage bits that the hardware's 16 KiB leaf
 * folds together: 13 + 11 + 3 + 12 == the 39-bit input address size. The
 * separate DXGK_PTE input carries those logical entries; PageTableSizeInBytes
 * is the hardware allocation, so the UAT leaf remains 2048 entries / 16 KiB.
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryPageTableLevelDesc(PAGXW_ADAPTER Adapter,
                                            const DXGKARG_QUERYADAPTERINFO *Query)
{
    const DXGK_QUERYPAGETABLELEVELDESCIN *in;
    DXGK_PAGE_TABLE_LEVEL_DESC *desc;

    if (Query->InputDataSize < sizeof(DXGK_QUERYPAGETABLELEVELDESCIN) ||
        Query->OutputDataSize < sizeof(DXGK_PAGE_TABLE_LEVEL_DESC)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    in = (const DXGK_QUERYPAGETABLELEVELDESCIN *)Query->pInputData;
    desc = (DXGK_PAGE_TABLE_LEVEL_DESC *)Query->pOutputData;
    RtlZeroMemory(desc, sizeof(*desc));

    /* Record WHICH levels dxgkrnl asks about before validating: a request for
     * a level we do not report is itself the interesting datum. */
    agxw_probe_note_pagetable_level(&Adapter->Probe, in->LevelIndex);

    if (in->LevelIndex >= AGXW_PAGE_TABLE_LEVELS) {
        return STATUS_INVALID_PARAMETER;
    }

    return AgxwProfileLevelDesc(Adapter, in->LevelIndex, desc);
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_QUERYSEGMENT4
 *
 * Segment 1 is the system-memory aperture. Segment 2 is a CPU-visible,
 * firmware-reserved AGBP local carveout whose 64-KiB placements are four
 * directly representable 16-KiB AGX leaves.
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQuerySegment4(PAGXW_ADAPTER Adapter,
                                  const DXGKARG_QUERYADAPTERINFO *Query)
{
    const DXGK_QUERYSEGMENTIN4 *in;
    DXGK_QUERYSEGMENTOUT4 *out;
    DXGK_SEGMENTDESCRIPTOR4 *seg;
    DXGK_SEGMENTDESCRIPTOR4 *local;
    BYTE *suppliedDescriptors;
    UINT suppliedCount;
    UINT segmentCount;
    SIZE_T suppliedStride;

    if (Query->pInputData == NULL ||
        Query->InputDataSize < sizeof(DXGK_QUERYSEGMENTIN4)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Query->OutputDataSize < sizeof(DXGK_QUERYSEGMENTOUT4)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    in = (const DXGK_QUERYSEGMENTIN4 *)Query->pInputData;
    if (in->PhysicalAdapterIndex != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    out = (DXGK_QUERYSEGMENTOUT4 *)Query->pOutputData;

    /* The count query is identified by NbSegment==0.  The WDDM contract says
     * every other output member is undefined on that call, so do not even read
     * them before returning the count. */
    /* G17: expose Local Segment 2 when Option A's firmware-reserved contiguous
     * GPU pool is initialized; otherwise keep 1 segment (aperture only) for
     * 16-resource backwards compatibility. */
    {
        BOOLEAN g17 = AgxwUsesAgx3Backend(Adapter);
        BOOLEAN g17Local = AgxwG17LocalPoolReady(Adapter);
        BOOLEAN g17UmaReportedLocal =
            (g17 && !g17Local && Adapter->UmaDedicatedVramSize != 0u);

        segmentCount = (g17 && !g17Local && !g17UmaReportedLocal)
            ? 1u
            : AGXW_SEGMENT_COUNT;
        if (out->NbSegment == 0u) {
            out->NbSegment = segmentCount;
            return STATUS_SUCCESS;
        }

        suppliedCount = out->NbSegment;
        suppliedStride = out->SegmentDescriptorStride;
        suppliedDescriptors = out->pSegmentDescriptor;

        out->NbSegment = segmentCount;
        out->PagingBufferSegmentId = 0u;
        out->PagingBufferSize = (UINT)AGXW_PAGE_SIZE;
        out->PagingBufferPrivateDataSize = 0u;
        out->SegmentDescriptorStride = suppliedStride;

        if (suppliedCount < segmentCount) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (suppliedDescriptors == NULL ||
            suppliedStride < sizeof(DXGK_SEGMENTDESCRIPTOR4)) {
            return STATUS_BUFFER_TOO_SMALL;
        }

        seg = (DXGK_SEGMENTDESCRIPTOR4 *)(
            suppliedDescriptors +
            ((AGXW_SEGMENT_APERTURE - 1u) * suppliedStride));
        RtlZeroMemory(seg, sizeof(*seg));

        /*
         * There is no VRAM on this part. Everything is system memory reached
         * through the UAT, and the same physical pages are visible to both the CPU
         * and the GPU -- which is exactly what AppleAgxGpu's GEM_MMAP already does
         * (ioctl_gem.c:522-609).
         */
        seg->Flags.Aperture = 1;
        /* Same physical UMA pages does not imply I/O cache coherency. */
        seg->Flags.CacheCoherent = 0;
        /* 0.1.431: on G14 this segment holds the directly flippable primary.
         * 0.44.0.0: on J813 unified display owner, direct-scanout primaries are
         * backed directly by G17PrimaryPool pages in DISP0 SID0 DART with zero
         * per-frame CPU copies, so advertise DirectFlip on Segment 1. */
        seg->Flags.DirectFlip = (!g17 || AgxwIsUnifiedOwner(Adapter)) ? 1 : 0;
        /* VidMm may select its 64 KiB leaf format only when both allocation
         * alignment/size and the resident segment advertise this capability. */
        seg->Flags.Use64KBPages = 1;
        seg->Size = Adapter->ApertureSegmentSize;
        seg->CommitLimit = Adapter->ApertureSegmentSize;
        if (segmentCount == 1u || g17UmaReportedLocal) {
            /* Pure Dynamic UMA (zero static firmware VRAM carveout).
             * Classify the unified aperture as LocalBudgetGroup so DXGI/games
             * retain the full dynamic ~50%-RAM UMA budget. When
             * UmaDedicatedVramSize != 0, also publish a reporting-only local
             * memory Segment 2 (Aperture=0, CpuVisible=0,
             * PopulatedFromSystemMemory=0, LocalBudgetGroup=1): dxgmms2 skips
             * physical RAM allocation, keeps the dynamic UMA local budget group
             * (HasNonLocalBudgetGroup remains 0), and reports non-zero
             * DedicatedVideoMemory so Windows Settings -> System -> About,
             * dxdiag, and DXGI apps recognize the GPU. All allocations remain
             * restricted to Segment 1 while !AgxwG17LocalPoolReady(Adapter). */
            seg->Flags.LocalBudgetGroup = 1;
            seg->Flags.NonLocalBudgetGroup = 0;
            /* No scanout on the render-only adapter (Basic Display keeps it);
             * unified J813/J516c still owns scanout in Pure UMA. */
            seg->Flags.DirectFlip = AgxwIsUnifiedOwner(Adapter) ? 1 : 0;
            if (g17UmaReportedLocal) {
                local = (DXGK_SEGMENTDESCRIPTOR4 *)(
                    suppliedDescriptors +
                    ((AGXW_SEGMENT_LOCAL - 1u) * suppliedStride));
                RtlZeroMemory(local, sizeof(*local));
                local->Flags.Aperture = 0;
                local->Flags.CpuVisible = 0;
                local->Flags.PopulatedFromSystemMemory = 0;
                local->Flags.Use64KBPages = 1;
                local->Flags.DirectFlip = 0;
                local->Flags.LocalBudgetGroup = 1;
                local->Flags.NonLocalBudgetGroup = 0;
                local->BaseAddress.QuadPart = 0;
                local->CpuTranslatedAddress.QuadPart = 0;
                local->Size = Adapter->UmaDedicatedVramSize;
                local->CommitLimit = 0u;
                AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_QUERY_SEGMENT,
                                     AGXW_G17_REASON_OK, STATUS_SUCCESS, 2u,
                                     segmentCount | ((ULONGLONG)local->Size << 8));
                return STATUS_SUCCESS;
            }
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_QUERY_SEGMENT,
                                 AGXW_G17_REASON_OK, STATUS_SUCCESS, 0u,
                                 segmentCount | ((ULONGLONG)seg->Size << 8));
            return STATUS_SUCCESS;
        }
        /* Native render BOs may move between this aperture and the local memory
         * segment. VidMm rejects a supported segment set that mixes a budgeted
         * segment with one outside both budget groups, so classify the system
         * memory aperture as non-local and the reserved memory segment as local. */
        seg->Flags.NonLocalBudgetGroup = 1;

        if (g17Local) {
            uint64_t poolBase = Adapter->BackingPoolPartition.vidmm_local_base;
            uint64_t poolSize = Adapter->BackingPoolPartition.vidmm_local_size;

            if (poolSize < AGXW_UNIFIED_LOCAL_POOL_MIN_SIZE ||
                poolSize > AGXW_UNIFIED_LOCAL_POOL_MAX_SIZE ||
                ((poolBase | poolSize) & (AGXW_UNIFIED_LOCAL_POOL_ALIGN - 1u)) != 0u ||
                poolBase > (uint64_t)MAXLONGLONG ||
                poolSize > (uint64_t)MAXSIZE_T) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        } else if (InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) == 0 ||
                   Adapter->BackingPoolPartition.vidmm_local_size <
                       AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE ||
                   Adapter->BackingPoolPartition.vidmm_local_size >
                       AGXW_BACKING_POOL_V1_MAX_DATA_SIZE ||
                   (Adapter->BackingPoolPartition.vidmm_local_base &
                    (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
                   Adapter->BackingPoolPartition.vidmm_local_base >
                       (uint64_t)MAXLONGLONG ||
                   Adapter->BackingPoolPartition.vidmm_local_size >
                       (uint64_t)MAXSIZE_T) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        local = (DXGK_SEGMENTDESCRIPTOR4 *)(
            suppliedDescriptors +
            ((AGXW_SEGMENT_LOCAL - 1u) * suppliedStride));
        RtlZeroMemory(local, sizeof(*local));
        local->Flags.CpuVisible = 1;
        local->Flags.Use64KBPages = 1;
        local->Flags.LocalBudgetGroup = 1;
        /* S9: DirectFlip remains 0 on local segment until display accepts local pages. */
        local->Flags.DirectFlip = 0;
        local->BaseAddress.QuadPart = (LONGLONG)
            Adapter->BackingPoolPartition.vidmm_local_base;
        local->CpuTranslatedAddress.QuadPart = (LONGLONG)
            Adapter->BackingPoolPartition.vidmm_local_base;
        local->Size = (SIZE_T)Adapter->BackingPoolPartition.vidmm_local_size;
        /* CommitLimit applies only to aperture segments. */
        local->CommitLimit = 0u;
        if (g17Local) {
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_QUERY_SEGMENT,
                                 AGXW_G17_REASON_OK, STATUS_SUCCESS, 1u,
                                 segmentCount | ((ULONGLONG)local->Size << 8));
        }
    }

    /*
     * PAGING BUFFER SEGMENT -- 0 means system memory, and 0 is correct here.
     *
     * This read AGXW_SEGMENT_APERTURE until the UTM/virtio-gpu prior art
     * flagged the paging-pool segment choice as a trap that turns every TDR
     * into an 0x7E. Re-deriving it from our own design rather than copying
     * their value: we report PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL,
     * so the paging buffer is a CPU-written scratch buffer that the GPU never
     * executes and never needs mapped. Placing it in the aperture segment would
     * make every paging operation depend on an aperture mapping being live --
     * including the paging operations issued during reset, when it may not be.
     * That is a deadlock that only manifests under TDR, i.e. only once something
     * has already gone wrong.
     *
     * System memory has no such dependency, costs nothing (every allocation is
     * system memory behind the UAT anyway), and removes the reset-path coupling
     * entirely.
     */
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_UMDRIVERPRIVATE -- the identity blob (CONTRACT.md SS2.4)
 *
 * This is how userspace recognises an AppleAgxWddm adapter. It is deliberately
 * answerable before any device or context exists, and deliberately truthful
 * even when firmware boot has failed -- an adapter that cannot say what it is
 * cannot be diagnosed.
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryUnifiedRuntime(PAGXW_ADAPTER Adapter,
    struct agxw_unified_runtime_capabilities *Output)
{
    const struct agxw_hardware_profile *profile;
    BOOLEAN completionOk;
    uint32_t expectedChipId;
    uint32_t expectedGen;
    uint32_t expectedVariant;

    RtlZeroMemory(Output, sizeof(*Output));
    if (!AgxwIsUnifiedOwner(Adapter))
        return STATUS_NOT_SUPPORTED;
    profile = AgxwHardwareProfile(Adapter);
    if (profile->id == AGXW_PROFILE_J813 || profile->id == AGXW_PROFILE_J704) {
        completionOk = (Adapter->DisplayScanoutCaps.completion_source ==
                            APPLE_DISPLAY_COMPLETION_H17G_D590_POLLED ||
                        Adapter->DisplayScanoutCaps.completion_source ==
                            APPLE_DISPLAY_COMPLETION_H17G_D590_IRQ);
    } else if (profile->id == AGXW_PROFILE_J516C || profile->id == AGXW_PROFILE_J514S ||
               profile->id == AGXW_PROFILE_J313 || profile->id == AGXW_PROFILE_J804) {
        completionOk = (Adapter->DisplayScanoutCaps.completion_source ==
                            APPLE_DISPLAY_COMPLETION_V27_D594_POLLED ||
                        Adapter->DisplayScanoutCaps.completion_source ==
                            APPLE_DISPLAY_COMPLETION_V27_D594_IRQ);
    } else {
        completionOk = (Adapter->DisplayScanoutCaps.completion_source ==
                            APPLE_DISPLAY_COMPLETION_V27_D594_POLLED ||
                        Adapter->DisplayScanoutCaps.completion_source ==
                            APPLE_DISPLAY_COMPLETION_V27_D594_IRQ ||
                        Adapter->DisplayScanoutCaps.completion_source ==
                            APPLE_DISPLAY_COMPLETION_H17G_D590_POLLED ||
                        Adapter->DisplayScanoutCaps.completion_source ==
                            APPLE_DISPLAY_COMPLETION_H17G_D590_IRQ);
    }
    expectedChipId = agxw_profile_chip_id(profile);
    expectedGen = agxw_profile_gpu_generation(profile);
    expectedVariant = agxw_profile_chip_variant(profile);
    if (!Adapter->Started || Adapter->Stopping || Adapter->PnpRetainedStop ||
        !Adapter->DisplayStarted || !Adapter->G17PrimaryWriteContract ||
        Adapter->G17Session == NULL || Adapter->G17PrimaryPool == NULL ||
        InterlockedCompareExchange(&Adapter->DisplayScanoutMode, 0, 0) !=
            AGXW_DISPLAY_SCANOUT_DIRECT_V3 ||
        !completionOk ||
        Adapter->DisplayScanoutCaps.retirement_model !=
            APPLE_DISPLAY_RETIREMENT_EXACT_SWAP)
        return STATUS_DEVICE_NOT_READY;
    if (Adapter->Identity.magic != AGXW_ADAPTER_IDENTITY_MAGIC ||
        Adapter->Identity.version != AGXW_ADAPTER_IDENTITY_VERSION ||
        Adapter->Identity.struct_size != sizeof(Adapter->Identity) ||
        Adapter->Identity.contract_version != AGXW_CONTRACT_VERSION ||
        Adapter->Identity.chip_id != expectedChipId ||
        Adapter->Identity.gpu_generation != expectedGen ||
        Adapter->Identity.gpu_variant != expectedVariant ||
        Adapter->Identity.params_blob_size != AGXW_PARAMS_GLOBAL_G17_SIZE ||
        Adapter->Identity.submit_private_max_version != AGXW_SUBMIT_PRIVATE_VERSION_V6)
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    Output->magic = AGXW_UNIFIED_RUNTIME_MAGIC;
    Output->version = AGXW_UNIFIED_RUNTIME_VERSION;
    Output->struct_size = sizeof(*Output);
    Output->flags = AGXW_UNIFIED_RUNTIME_BRIDGE_REQUIRED;
    Output->identity = Adapter->Identity;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryUmdPrivate(PAGXW_ADAPTER Adapter,
                                    const DXGKARG_QUERYADAPTERINFO *Query)
{
    if (Query->OutputDataSize == sizeof(struct agxw_unified_runtime_capabilities))
        return AgxwQueryUnifiedRuntime(Adapter, Query->pOutputData);
    if (Query->OutputDataSize ==
        sizeof(struct agxw_paging_diagnostics)) {
        struct agxw_paging_diagnostics *diagnosticsOutput =
            (struct agxw_paging_diagnostics *)Query->pOutputData;

        if (Adapter->Started && AgxwUsesAgx3Backend(Adapter) &&
            KeGetCurrentIrql() == PASSIVE_LEVEL) {
            AgxwG17DiagFlushToRegistry(Adapter);
        }

        /* The diagnostics ABI is intentionally large and append-only.  It is
         * already the caller's validated output buffer, and every operation
         * below is a non-fallible scalar snapshot.  Populate that buffer in
         * place so QueryAdapterInfo cannot consume most of the ARM64 kernel
         * stack merely to copy an identical temporary aggregate. */
#define diagnostics (*diagnosticsOutput)

        RtlZeroMemory(diagnosticsOutput, sizeof(*diagnosticsOutput));
        diagnostics.magic = AGXW_PAGING_DIAGNOSTICS_MAGIC;
        diagnostics.version = AGXW_PAGING_DIAGNOSTICS_VERSION;
        diagnostics.struct_size = sizeof(diagnostics);
        /* v88: publish the gate FIRST, so a dump is self-describing before a
         * reader gets as far as any capture field.  Anything below
         * AGXW_DIAG_LEVEL_FULL means the submit/render capture arrays in this
         * blob read AGXW_DIAG_NOT_CAPTURED and were never measured. */
        diagnostics.diagnostics_level = AgxwDiagnosticsLevel(Adapter);
        diagnostics.reserved_v88_tail = 0u;
        diagnostics.failure_count = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingFailureCount, 0, 0);
        diagnostics.failure_status = InterlockedCompareExchange(
            &Adapter->PagingFailureStatus, 0, 0);
        diagnostics.failure_operation = InterlockedCompareExchange(
            &Adapter->PagingFailureOperation, 0, 0);
        diagnostics.poisoned = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0);
        diagnostics.aperture_mapping_count = Adapter->ApertureMappingCount;
        diagnostics.page_table_shadow_count = Adapter->PageTableShadowCount;
        diagnostics.user_uat_live_count = Adapter->UserUat.live_count;
        diagnostics.last_completed_fence =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LastCompletedFence, 0, 0);
        diagnostics.legacy_notification_count =
            Adapter->LegacySchedulerCount;
        diagnostics.scheduler_timer_armed =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SchedulerCompletionTimerArmed, 0, 0);
        diagnostics.completion_poisoned =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionPoisoned, 0, 0);
        diagnostics.accepted_submission_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AcceptedSubmissionCount, 0, 0);
        diagnostics.publication_in_flight =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmissionPublicationInFlight, 0, 0);
        diagnostics.allocation_count = Adapter->AllocationCount;
        diagnostics.allocation_shadow_bound_pages =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationShadowBoundPages, 0, 0);
        diagnostics.allocation_shadow_dirty_pages =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationShadowDirtyPages, 0, 0);
        diagnostics.allocation_shadow_sync_failures =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationShadowSyncFailures, 0, 0);
        diagnostics.allocation_shadow_copy_in_bytes =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->AllocationShadowCopyInBytes, 0, 0);
        diagnostics.allocation_shadow_copy_out_bytes =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->AllocationShadowCopyOutBytes, 0, 0);
        diagnostics.hardware_completion_poll_armed =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollTimerArmed, 0, 0);
        diagnostics.hardware_completion_poll_arm_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollArmCount, 0, 0);
        diagnostics.hardware_completion_poll_fire_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollFireCount, 0, 0);
        diagnostics.hardware_completion_poll_drain_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollDrainCount, 0, 0);
        diagnostics.failure_detail = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingFailureDetail, 0, 0);
        diagnostics.update_flags = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdateFlags, 0, 0);
        diagnostics.page_table_level =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateLevel, 0, 0);
        diagnostics.start_index = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdateStartIndex, 0, 0);
        diagnostics.entry_count = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdateEntryCount, 0, 0);
        diagnostics.allocation_present =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateAllocationPresent, 0, 0);
        diagnostics.update_mode = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdateMode, 0, 0);
        diagnostics.pte_page_table_page_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdatePtePageSize, 0, 0);
        diagnostics.pte_valid = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdatePteValid, 0, 0);
        diagnostics.pte_segment = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdatePteSegment, 0, 0);
        diagnostics.first_pte_va_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstVaLow, 0, 0);
        diagnostics.first_pte_va_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstVaHigh, 0, 0);
        diagnostics.allocation_offset_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateAllocationOffsetLow, 0, 0);
        diagnostics.allocation_offset_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateAllocationOffsetHigh, 0, 0);
        diagnostics.pte_page_address_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdatePteAddressLow, 0, 0);
        diagnostics.pte_page_address_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdatePteAddressHigh, 0, 0);
        diagnostics.update_driver_protection_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateDriverProtectionLow, 0, 0);
        diagnostics.update_driver_protection_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateDriverProtectionHigh, 0, 0);
        diagnostics.update_effective_driver_protection_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateEffectiveDriverProtectionLow, 0, 0);
        diagnostics.update_effective_driver_protection_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateEffectiveDriverProtectionHigh, 0, 0);
        diagnostics.update_protection_canonicalization_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateProtectionCanonicalizationCount,
                0, 0);
        diagnostics.update_protection_canonicalization_reason =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateProtectionCanonicalizationReason,
                0, 0);
        diagnostics.update_first_pte_flags_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteFlagsLow, 0, 0);
        diagnostics.update_first_pte_flags_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteFlagsHigh, 0, 0);
        diagnostics.update_first_pte_no_execute =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteNoExecute, 0, 0);
        diagnostics.update_first_pte_read_only =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteReadOnly, 0, 0);
        diagnostics.update_first_pte_zero =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteZero, 0, 0);
        diagnostics.update_first_pte_large_page =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteLargePage, 0, 0);
        diagnostics.update_allocation_size_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateAllocationSizeLow, 0, 0);
        diagnostics.update_allocation_size_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateAllocationSizeHigh, 0, 0);
        diagnostics.allocation_fallback_capacity =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationFallbackCapacity, 0, 0);
        diagnostics.allocation_fallback_in_use =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationFallbackInUse, 0, 0);
        diagnostics.allocation_fallback_high_water =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationFallbackHighWater, 0, 0);
        diagnostics.allocation_fallback_exhaustions =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationFallbackExhaustions, 0, 0);
        diagnostics.allocation_shadow_lookup_count =
            Adapter->AllocationShadowLookupCount;
        diagnostics.allocation_shadow_lookup_generation_low =
            (uint32_t)Adapter->AllocationShadowLookupGeneration;
        diagnostics.allocation_shadow_lookup_generation_high =
            (uint32_t)(Adapter->AllocationShadowLookupGeneration >> 32);
        diagnostics.display_scanout_mode =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutMode, 0, 0);
        diagnostics.display_scanout_caps_version =
            Adapter->DisplayScanoutCaps.version;
        diagnostics.display_completion_source =
            Adapter->DisplayScanoutCaps.completion_source;
        diagnostics.display_retirement_model =
            Adapter->DisplayScanoutCaps.retirement_model;
        diagnostics.display_map_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutMapCount, 0, 0);
        diagnostics.display_resync_flip_queued =
            AgxwDiagRead32(&Adapter->DisplayResyncFlipQueuedCount);
        diagnostics.display_resync_bail_reason =
            AgxwDiagRead32(&Adapter->DisplayResyncBailReason);
        diagnostics.vidpn_visibility_on_count =
            AgxwDiagRead32(&Adapter->VidPnVisibilityOnCount);
        diagnostics.vidpn_visibility_off_count =
            AgxwDiagRead32(&Adapter->VidPnVisibilityOffCount);
        diagnostics.vidpn_visibility_last =
            AgxwDiagRead32(&Adapter->VidPnVisibilityLast);
        diagnostics.vidpn_visibility_last_source =
            AgxwDiagRead32(&Adapter->VidPnVisibilityLastSource);
        diagnostics.display_present_attempt_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutPresentAttemptCount, 0, 0);
        diagnostics.display_present_submitted_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutPresentSubmittedCount, 0, 0);
        diagnostics.display_present_uncertain_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutPresentUncertainCount, 0, 0);
        diagnostics.display_completion_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutCompletionCount, 0, 0);
        diagnostics.display_completion_completed_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutCompletionCompletedCount, 0, 0);
        diagnostics.display_completion_abandoned_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutCompletionAbandonedCount, 0, 0);
        diagnostics.display_retirement_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutRetirementCount, 0, 0);
        diagnostics.display_occluded_status_count =
            AgxwDiagRead32(&Adapter->DisplayOccludedStatusCount);
        diagnostics.display_occluded_immediate_retire_count =
            AgxwDiagRead32(
                &Adapter->DisplayOccludedImmediateRetireCount);
        diagnostics.display_occluded_defer_attempt_count =
            AgxwDiagRead32(&Adapter->DisplayOccludedDeferAttemptCount);
        diagnostics.display_occluded_defer_success_count =
            AgxwDiagRead32(&Adapter->DisplayOccludedDeferSuccessCount);
        diagnostics.display_occluded_defer_failure_count =
            AgxwDiagRead32(&Adapter->DisplayOccludedDeferFailureCount);
        diagnostics.display_occluded_retry_reference_acquired_count =
            AgxwDiagRead32(
                &Adapter->DisplayOccludedRetryReferenceAcquiredCount);
        diagnostics.display_occluded_retry_reference_validation_released_count =
            AgxwDiagRead32(
                &Adapter
                     ->DisplayOccludedRetryReferenceValidationReleasedCount);
        diagnostics.display_occluded_retry_reference_acquired_transferred_count =
            AgxwDiagRead32(
                &Adapter
                     ->DisplayOccludedRetryReferenceAcquiredTransferredCount);
        diagnostics.display_refresh_hz =
            Adapter->Display.ActiveRefreshHz;
        diagnostics.display_refresh_millihz =
            Adapter->Display.ActiveRefreshMilliHz;
        diagnostics.display_dcp_timing_fps_16_16 =
            Adapter->Display.ActiveDcpTimingFps16_16;
        diagnostics.display_vsync_period_100ns =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayVsyncPeriod100ns, 0, 0);
        diagnostics.display_vsync_enabled =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayVsyncEnabled, 0, 0);
        {
            uint64_t callbackCount = (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayVsyncCallbackCount, 0, 0);
            uint64_t notifyCount = (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayVsyncNotifyCount, 0, 0);

            diagnostics.display_vsync_callback_count_low =
                (uint32_t)callbackCount;
            diagnostics.display_vsync_callback_count_high =
                (uint32_t)(callbackCount >> 32);
            diagnostics.display_vsync_notify_count_low =
                (uint32_t)notifyCount;
            diagnostics.display_vsync_notify_count_high =
                (uint32_t)(notifyCount >> 32);
        }
        diagnostics.display_resume_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->Display.RefreshResumeSuccessCount, 0, 0);
        diagnostics.display_resume_rate_mismatch_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->Display.RefreshResumeRateMismatchCount, 0, 0);
        diagnostics.display_resume_last_status =
            InterlockedCompareExchange(
                &Adapter->Display.RefreshResumeLastStatus, 0, 0);
        diagnostics.display_resume_selected_fps_16_16 =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->Display.RefreshResumeSelectedFps16_16, 0, 0);
        diagnostics.display_fixed_120_enabled =
            Adapter->Display.ActiveFixed120Enabled ? 1u : 0u;
        diagnostics.display_dcp_client_mode =
            (uint32_t)Adapter->Display.DcpPlatform.Rtkit.DcpClientMode;
        diagnostics.display_iomfb_client_open =
            Adapter->Display.DcpPlatform.Rtkit.IomfbClientOpen ? 1u : 0u;
        diagnostics.queue_create_failure_step =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueCreateFailureStep, 0, 0);
        diagnostics.queue_create_failure_status =
            InterlockedCompareExchange(
                &Adapter->QueueCreateFailureStatus, 0, 0);
        diagnostics.root_publish_failure_reason =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishFailureReason, 0, 0);
        diagnostics.root_publish_device_references =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishDeviceReferences, 0, 0);
        diagnostics.root_publish_matching_vm_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishMatchingVmCount, 0, 0);
        diagnostics.root_publish_old_root_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishOldRootLow, 0, 0);
        diagnostics.root_publish_old_root_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishOldRootHigh, 0, 0);
        diagnostics.root_publish_new_root_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishNewRootLow, 0, 0);
        diagnostics.root_publish_new_root_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishNewRootHigh, 0, 0);
        diagnostics.submit_generation =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagGeneration, 0, 0);
        diagnostics.submit_phase = (uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitDiagPhase, 0, 0);
        diagnostics.submit_vm_id = (uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitDiagVmId, 0, 0);
        diagnostics.submit_queue_id = (uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitDiagQueueId, 0, 0);
        diagnostics.submit_hardware_command_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagHardwareCommandCount, 0, 0);
        diagnostics.submit_notification_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagNotificationCount, 0, 0);
        diagnostics.submit_pipe_mask =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagPipeMask, 0, 0);
        for (uint32_t index = 0u; index < 3u; index++) {
            diagnostics.submit_command_count[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagCommandCount[index], 0, 0);
            diagnostics.submit_event_count[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagEventCount[index], 0, 0);
        }
        diagnostics.submit_cdm_base_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmBaseLow, 0, 0);
        diagnostics.submit_cdm_base_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmBaseHigh, 0, 0);
        diagnostics.submit_cdm_end_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmEndLow, 0, 0);
        diagnostics.submit_cdm_end_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmEndHigh, 0, 0);
        diagnostics.submit_cdm_walk_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagCdmWalkStatus, 0, 0);
        diagnostics.submit_cdm_physical_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmPhysicalLow, 0, 0);
        diagnostics.submit_cdm_physical_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmPhysicalHigh, 0, 0);
        for (uint32_t index = 0u; index < 4u; index++)
            diagnostics.submit_cdm_word[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagCdmWord[index], 0, 0);
        diagnostics.submit_usc_base_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagUscBaseLow, 0, 0);
        diagnostics.submit_usc_base_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagUscBaseHigh, 0, 0);
        diagnostics.submit_usc_walk_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagUscWalkStatus, 0, 0);
        diagnostics.submit_usc_physical_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagUscPhysicalLow, 0, 0);
        diagnostics.submit_usc_physical_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagUscPhysicalHigh, 0, 0);
        diagnostics.submit_work_dva_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagWorkDvaLow, 0, 0);
        diagnostics.submit_work_dva_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagWorkDvaHigh, 0, 0);
        diagnostics.submit_compute_ring_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagComputeRingCount, 0, 0);
        diagnostics.submit_target_stamp =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagTargetStamp, 0, 0);
        diagnostics.submit_ddi_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiEntryCount, 0, 0);
        diagnostics.submit_ddi_stage =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiStage, 0, 0);
        diagnostics.submit_ddi_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagDdiStatus, 0, 0);
        diagnostics.submit_ddi_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFailureCount, 0, 0);
        diagnostics.submit_ddi_first_failure_stage =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailureStage, 0, 0);
        diagnostics.submit_ddi_first_failure_status =
            InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailureStatus, 0, 0);
        diagnostics.submit_ddi_last_success_entry =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiLastSuccessEntry, 0, 0);
        diagnostics.submit_ddi_first_failure_entry =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailureEntry, 0, 0);
        diagnostics.submit_ddi_first_failure_pid =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailurePid, 0, 0);
        diagnostics.submit_ddi_first_failure_context_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailureContextLow, 0, 0);
        diagnostics.submit_ddi_first_failure_context_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailureContextHigh, 0, 0);
        diagnostics.submit_ddi_first_failure_fence_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailureFenceLow, 0, 0);
        diagnostics.submit_ddi_first_failure_fence_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailureFenceHigh, 0, 0);
        diagnostics.submit_ddi_first_failure_vm =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailureVm, 0, 0);
        diagnostics.submit_ddi_first_failure_owner_pid =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailureOwnerPid, 0, 0);
        diagnostics.submit_ddi_first_failure_plan_va_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailurePlanVaLow, 0, 0);
        diagnostics.submit_ddi_first_failure_plan_va_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFirstFailurePlanVaHigh, 0, 0);
        {
            LARGE_INTEGER frequency;

            (void)KeQueryPerformanceCounter(&frequency);
            diagnostics.submit_perf_qpc_frequency =
                (uint64_t)frequency.QuadPart;
        }
#define AGXW_COPY_PERF_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_PERF_U64(submit_perf_calls, SubmitPerfCalls);
        AGXW_COPY_PERF_U64(submit_perf_ticks, SubmitPerfTicks);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_calls, SubmitPerfReadSetCalls);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_ranges, SubmitPerfReadSetRanges);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_bytes, SubmitPerfReadSetBytes);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_pages, SubmitPerfReadSetPages);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_shadow_pages,
            SubmitPerfReadSetShadowPages);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_direct_pages,
            SubmitPerfReadSetDirectPages);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_unmapped_pages,
            SubmitPerfReadSetUnmappedPages);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_ticks, SubmitPerfReadSetTicks);
        AGXW_COPY_PERF_U64(
            submit_perf_read_retain_calls, SubmitPerfReadRetainCalls);
        AGXW_COPY_PERF_U64(
            submit_perf_read_retain_pages, SubmitPerfReadRetainPages);
        AGXW_COPY_PERF_U64(
            submit_perf_read_retain_refs, SubmitPerfReadRetainRefs);
        AGXW_COPY_PERF_U64(
            submit_perf_read_retain_ticks, SubmitPerfReadRetainTicks);
        AGXW_COPY_PERF_U64(
            submit_perf_write_retain_calls, SubmitPerfWriteRetainCalls);
        AGXW_COPY_PERF_U64(
            submit_perf_write_retain_pages, SubmitPerfWriteRetainPages);
        AGXW_COPY_PERF_U64(
            submit_perf_write_retain_refs, SubmitPerfWriteRetainRefs);
        AGXW_COPY_PERF_U64(
            submit_perf_write_retain_ticks, SubmitPerfWriteRetainTicks);
        AGXW_COPY_PERF_U64(
            submit_perf_writeback_calls, SubmitPerfWritebackCalls);
        AGXW_COPY_PERF_U64(
            submit_perf_writeback_refs, SubmitPerfWritebackRefs);
        AGXW_COPY_PERF_U64(
            submit_perf_writeback_ticks, SubmitPerfWritebackTicks);
        AGXW_COPY_PERF_U64(
            submit_perf_writeback_batch_attempts,
            SubmitPerfWritebackBatchAttempts);
        AGXW_COPY_PERF_U64(
            submit_perf_writeback_batch_successes,
            SubmitPerfWritebackBatchSuccesses);
        AGXW_COPY_PERF_U64(
            submit_perf_writeback_batch_refs,
            SubmitPerfWritebackBatchRefs);
        AGXW_COPY_PERF_U64(
            submit_perf_writeback_batch_fallbacks,
            SubmitPerfWritebackBatchFallbacks);
        AGXW_COPY_PERF_U64(
            submit_perf_writeback_deferred_refs,
            SubmitPerfWritebackDeferredRefs);
        AGXW_COPY_PERF_U64(
            submit_perf_writeback_canonical_refs,
            SubmitPerfWritebackCanonicalRefs);
        /* v106: what the vsync worker published, against what dxgkrnl asked
         * for.  These are not gated on the diagnostics level the way the
         * submit stage timings are -- they are three interlocked reads on a
         * 60 Hz path, and a boot that cannot answer "did we ever name a
         * retired buffer" costs another boot to re-take. */
        AGXW_COPY_PERF_U64(
            display_vsync_notify_legacy_count,
            DisplayVsyncNotifyLegacyCount);
        AGXW_COPY_PERF_U64(
            display_vsync_notify_mpo_count, DisplayVsyncNotifyMpoCount);
        AGXW_COPY_PERF_U64(
            display_vsync_notify_mpo2_count, DisplayVsyncNotifyMpo2Count);
        AGXW_COPY_PERF_U64(
            display_vsync_last_reported_address,
            DisplayVsyncLastReportedAddress);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_flush_ticks, SubmitPerfReadSetFlushTicks);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_flush_runs, SubmitPerfReadSetFlushRuns);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_flush_pages, SubmitPerfReadSetFlushPages);
        AGXW_COPY_PERF_U64(
            submit_perf_read_set_flush_fallback_pages,
            SubmitPerfReadSetFlushFallbackPages);
        AGXW_COPY_PERF_U64(
            submit_perf_barrier_wait_ticks, SubmitPerfBarrierWaitTicks);
        AGXW_COPY_PERF_U64(
            submit_perf_barrier_wait_sleeps, SubmitPerfBarrierWaitSleeps);
        AGXW_COPY_PERF_U64(
            submit_perf_transport_wait_ticks, SubmitPerfTransportWaitTicks);
        AGXW_COPY_PERF_U64(
            submit_perf_transport_wait_sleeps, SubmitPerfTransportWaitSleeps);
        AGXW_COPY_PERF_U64(
            display_first_frame_held_count, DisplayFirstFrameHeldCount);
        AGXW_COPY_PERF_U64(
            display_first_frame_forced_count, DisplayFirstFrameForcedCount);
#undef AGXW_COPY_PERF_U64
        diagnostics.allocation_shadow_gate_bypass_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationShadowGateBypassCount, 0, 0);
        diagnostics.allocation_shadow_gate_acquire_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationShadowGateAcquireCount, 0, 0);
        diagnostics.allocation_shadow_gate_wait_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationShadowGateWaitCount, 0, 0);
        diagnostics.set_address_primary_segment =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SetAddressTrace.SetAddressPrimarySegment, 0, 0);
        diagnostics.set_address_primary_address_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SetAddressTrace.SetAddressPrimaryAddressLow, 0, 0);
        diagnostics.set_address_primary_address_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SetAddressTrace.SetAddressPrimaryAddressHigh, 0, 0);
        diagnostics.display_swap_start_failures =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplaySwapStartFailures, 0, 0);
        diagnostics.display_swap_start_fail_reason =
            (uint32_t)InterlockedCompareExchange(
                &AppleDisplaySwapStartFailReason, 0, 0);
        diagnostics.display_isr_ring_backpressure =
            (uint32_t)InterlockedCompareExchange(
                &AppleDisplayIsrRingBackpressure, 0, 0);
        diagnostics.display_isr_gate_reason =
            (uint32_t)InterlockedCompareExchange(
                &AppleDisplayIsrGateReason, 0, 0);
        diagnostics.display_isr_gated_entries =
            (uint32_t)InterlockedCompareExchange(
                &AppleDisplayIsrGatedEntries, 0, 0);
        diagnostics.display_isr_gate_discards =
            (uint32_t)InterlockedCompareExchange(
                &AppleDisplayIsrGateDiscards, 0, 0);
        diagnostics.display_swap_start_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplaySwapStartTicks, 0, 0);
        diagnostics.display_swap_start_count =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplaySwapStartCount, 0, 0);
        diagnostics.display_swap_start_max_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplaySwapStartMax, 0, 0);
        diagnostics.display_swap_submit_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplaySwapSubmitTicks, 0, 0);
        diagnostics.display_swap_submit_count =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplaySwapSubmitCount, 0, 0);
        diagnostics.display_swap_submit_max_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplaySwapSubmitMax, 0, 0);
        diagnostics.display_present_lock_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplayPresentLockTicks, 0, 0);
        diagnostics.display_present_lock_count =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplayPresentLockCount, 0, 0);
        diagnostics.display_present_lock_max_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplayPresentLockMax, 0, 0);
        diagnostics.display_present_drain_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplayPresentDrainTicks, 0, 0);
        diagnostics.display_present_drain_count =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplayPresentDrainCount, 0, 0);
        diagnostics.display_present_drain_max_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &AppleDisplayPresentDrainMax, 0, 0);
        diagnostics.set_address_flags =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SetAddressTrace.SetAddressFlags, 0, 0);
        diagnostics.display_present_scanout_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayPresentScanoutTicks, 0, 0);
        diagnostics.display_present_scanout_count =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayPresentScanoutCount, 0, 0);
        diagnostics.display_present_scanout_max_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayPresentScanoutMaxTicks, 0, 0);
#define AGXW_COPY_PRESENT_STAGE(Field, Member)                           \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_PRESENT_STAGE(
            present_stage_queue_ticks, PresentStageQueueTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_queue_count, PresentStageQueueCount);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_queue_max_ticks, PresentStageQueueMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_map_ticks, PresentStageMapTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_map_count, PresentStageMapCount);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_map_max_ticks, PresentStageMapMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_dcp_ticks, PresentStageDcpTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_dcp_count, PresentStageDcpCount);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_dcp_max_ticks, PresentStageDcpMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_drain_ticks, PresentStageDrainTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_drain_count, PresentStageDrainCount);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_drain_max_ticks, PresentStageDrainMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_retire_ticks, PresentStageRetireTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_retire_count, PresentStageRetireCount);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_retire_max_ticks, PresentStageRetireMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_retire_vsync_ticks, PresentStageRetireVsyncTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_turnaround_ticks, PresentStageTurnaroundTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_turnaround_count, PresentStageTurnaroundCount);
        AGXW_COPY_PRESENT_STAGE(
            present_stage_turnaround_max_ticks,
            PresentStageTurnaroundMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_round_trip_ticks, PresentRoundTripTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_round_trip_count, PresentRoundTripCount);
        AGXW_COPY_PRESENT_STAGE(
            present_round_trip_max_ticks, PresentRoundTripMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_wake_flip_worker_ticks, PresentWakeFlipWorkerTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_wake_flip_worker_count, PresentWakeFlipWorkerCount);
        AGXW_COPY_PRESENT_STAGE(
            present_wake_flip_worker_max_ticks,
            PresentWakeFlipWorkerMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_wake_vsync_worker_ticks, PresentWakeVsyncWorkerTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_wake_vsync_worker_count, PresentWakeVsyncWorkerCount);
        AGXW_COPY_PRESENT_STAGE(
            present_wake_vsync_worker_max_ticks,
            PresentWakeVsyncWorkerMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_wake_dpc_ticks, PresentWakeDpcTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_wake_dpc_count, PresentWakeDpcCount);
        AGXW_COPY_PRESENT_STAGE(
            present_wake_dpc_max_ticks, PresentWakeDpcMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_vsync_notify_ticks, PresentVsyncNotifyTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_vsync_notify_count, PresentVsyncNotifyCostCount);
        AGXW_COPY_PRESENT_STAGE(
            present_vsync_notify_max_ticks, PresentVsyncNotifyMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            present_vsync_tick_coalesced, PresentVsyncTickCoalesced);
        AGXW_COPY_PRESENT_STAGE(
            present_vsync_synchronize_busy, PresentVsyncSynchronizeBusy);
        AGXW_COPY_PRESENT_STAGE(
            submit_to_completion_ticks, SubmitToCompletionTicks);
        AGXW_COPY_PRESENT_STAGE(
            submit_to_completion_count, SubmitToCompletionCount);
        AGXW_COPY_PRESENT_STAGE(
            submit_to_completion_max_ticks, SubmitToCompletionMaxTicks);
        AGXW_COPY_PRESENT_STAGE(
            submit_to_completion_unmatched, SubmitToCompletionUnmatched);
#undef AGXW_COPY_PRESENT_STAGE
#define AGXW_COPY_EXEC_U32(Field, Member)                               \
        diagnostics.Field = (uint32_t)InterlockedCompareExchange(       \
            &Adapter->Member, 0, 0)
#define AGXW_COPY_EXEC_S32(Field, Member)                               \
        diagnostics.Field = (int32_t)InterlockedCompareExchange(        \
            &Adapter->Member, 0, 0)
#define AGXW_COPY_EXEC_U64(Field, Member)                               \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(     \
            &Adapter->Member, 0, 0)
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_count, SubmitExecFailureCount);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_boundary, SubmitExecFailureBoundary);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_command_index,
            SubmitExecFailureCommandIndex);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_pipeline_index,
            SubmitExecFailurePipelineIndex);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_sync_mode, SubmitExecFailureSyncMode);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_clean_pipeline_covered,
            SubmitExecFailureCleanPipelineCovered);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_clean_code_covered,
            SubmitExecFailureCleanCodeCovered);
        AGXW_COPY_EXEC_S32(
            submit_exec_failure_pipeline_walk_status,
            SubmitExecFailurePipelineWalkStatus);
        AGXW_COPY_EXEC_S32(
            submit_exec_failure_code_walk_status,
            SubmitExecFailureCodeWalkStatus);
        AGXW_COPY_EXEC_S32(
            submit_exec_failure_republish_status,
            SubmitExecFailureRepublishStatus);
        AGXW_COPY_EXEC_S32(
            submit_exec_failure_post_copy_status,
            SubmitExecFailurePostCopyStatus);
        AGXW_COPY_EXEC_S32(
            submit_exec_failure_shadow_status,
            SubmitExecFailureShadowStatus);
        AGXW_COPY_EXEC_S32(
            submit_exec_failure_direct_status,
            SubmitExecFailureDirectStatus);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_direct_cache_class,
            SubmitExecFailureDirectCacheClass);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_source_nonzero_words,
            SubmitExecFailureSourceNonzeroWords);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_shadow_nonzero_words,
            SubmitExecFailureShadowNonzeroWords);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_post_nonzero_words,
            SubmitExecFailurePostNonzeroWords);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_post_first_nonzero_word,
            SubmitExecFailurePostFirstNonzeroWord);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_post_hash, SubmitExecFailurePostHash);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_source_hash, SubmitExecFailureSourceHash);
        AGXW_COPY_EXEC_U32(
            submit_exec_failure_shadow_hash, SubmitExecFailureShadowHash);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_pipeline_va, SubmitExecFailurePipelineVa);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_code_va, SubmitExecFailureCodeVa);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_pipeline_physical,
            SubmitExecFailurePipelinePhysical);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_pipeline_leaf,
            SubmitExecFailurePipelineLeaf);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_code_physical,
            SubmitExecFailureCodePhysical);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_code_leaf, SubmitExecFailureCodeLeaf);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_shadow_source_physical,
            SubmitExecFailureShadowSourcePhysical);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_mapping_generation,
            SubmitExecFailureMappingGeneration);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_direct_binding_generation,
            SubmitExecFailureDirectBindingGeneration);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_pfn_conflict_generation,
            SubmitExecFailurePfnConflictGeneration);
        AGXW_COPY_EXEC_U64(
            submit_exec_failure_shadow_generation,
            SubmitExecFailureShadowGeneration);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_count,
            SubmitComputeExecFailureCount);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_boundary,
            SubmitComputeExecFailureBoundary);
        AGXW_COPY_EXEC_S32(
            submit_compute_exec_failure_status,
            SubmitComputeExecFailureStatus);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_command_index,
            SubmitComputeExecFailureCommandIndex);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_sync_mode,
            SubmitComputeExecFailureSyncMode);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_cdm_block_type,
            SubmitComputeExecFailureCdmBlockType);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_code_offset,
            SubmitComputeExecFailureCodeOffset);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_zero_attribution,
            SubmitComputeExecFailureZeroAttribution);
        AGXW_COPY_EXEC_S32(
            submit_compute_exec_failure_cdm_copy_status,
            SubmitComputeExecFailureCdmCopyStatus);
        AGXW_COPY_EXEC_S32(
            submit_compute_exec_failure_pipeline_copy_status,
            SubmitComputeExecFailurePipelineCopyStatus);
        AGXW_COPY_EXEC_S32(
            submit_compute_exec_failure_code_copy_status,
            SubmitComputeExecFailureCodeCopyStatus);
        AGXW_COPY_EXEC_S32(
            submit_compute_exec_failure_cdm_snapshot_status,
            SubmitComputeExecFailureCdmSnapshotStatus);
        AGXW_COPY_EXEC_S32(
            submit_compute_exec_failure_pipeline_snapshot_status,
            SubmitComputeExecFailurePipelineSnapshotStatus);
        AGXW_COPY_EXEC_S32(
            submit_compute_exec_failure_code_snapshot_status,
            SubmitComputeExecFailureCodeSnapshotStatus);
        AGXW_COPY_EXEC_S32(
            submit_compute_exec_failure_shadow_capture_status,
            SubmitComputeExecFailureShadowCaptureStatus);
        AGXW_COPY_EXEC_S32(
            submit_compute_exec_failure_republish_status,
            SubmitComputeExecFailureRepublishStatus);
        AGXW_COPY_EXEC_S32(
            submit_compute_exec_failure_post_copy_status,
            SubmitComputeExecFailurePostCopyStatus);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_source_nonzero_words,
            SubmitComputeExecFailureSourceNonzeroWords);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_shadow_nonzero_words,
            SubmitComputeExecFailureShadowNonzeroWords);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_post_nonzero_words,
            SubmitComputeExecFailurePostNonzeroWords);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_source_hash,
            SubmitComputeExecFailureSourceHash);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_shadow_hash,
            SubmitComputeExecFailureShadowHash);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_post_hash,
            SubmitComputeExecFailurePostHash);
        AGXW_COPY_EXEC_U32(
            submit_compute_exec_failure_post_first_nonzero_word,
            SubmitComputeExecFailurePostFirstNonzeroWord);
        AGXW_COPY_EXEC_U64(
            submit_compute_exec_failure_cdm_cursor,
            SubmitComputeExecFailureCdmCursor);
        AGXW_COPY_EXEC_U64(
            submit_compute_exec_failure_cdm_end,
            SubmitComputeExecFailureCdmEnd);
        AGXW_COPY_EXEC_U64(
            submit_compute_exec_failure_shadow_source_physical,
            SubmitComputeExecFailureShadowSourcePhysical);
        AGXW_COPY_EXEC_U64(
            submit_compute_exec_failure_mapping_generation,
            SubmitComputeExecFailureMappingGeneration);
        AGXW_COPY_EXEC_U64(
            submit_compute_exec_failure_direct_binding_generation,
            SubmitComputeExecFailureDirectBindingGeneration);
        AGXW_COPY_EXEC_U64(
            submit_compute_exec_failure_pfn_conflict_generation,
            SubmitComputeExecFailurePfnConflictGeneration);
        AGXW_COPY_EXEC_U64(
            submit_compute_exec_failure_shadow_generation,
            SubmitComputeExecFailureShadowGeneration);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT; index++) {
            AGXW_COPY_EXEC_U64(
                submit_compute_exec_failure_range_va[index],
                SubmitComputeExecFailureRangeVa[index]);
            AGXW_COPY_EXEC_U64(
                submit_compute_exec_failure_range_physical[index],
                SubmitComputeExecFailureRangePhysical[index]);
            AGXW_COPY_EXEC_U64(
                submit_compute_exec_failure_range_leaf[index],
                SubmitComputeExecFailureRangeLeaf[index]);
            AGXW_COPY_EXEC_S32(
                submit_compute_exec_failure_range_walk_status[index],
                SubmitComputeExecFailureRangeWalkStatus[index]);
            AGXW_COPY_EXEC_S32(
                submit_compute_exec_failure_range_shadow_status[index],
                SubmitComputeExecFailureRangeShadowStatus[index]);
            AGXW_COPY_EXEC_S32(
                submit_compute_exec_failure_range_direct_status[index],
                SubmitComputeExecFailureRangeDirectStatus[index]);
            AGXW_COPY_EXEC_U32(
                submit_compute_exec_failure_range_cache_class[index],
                SubmitComputeExecFailureRangeCacheClass[index]);
            AGXW_COPY_EXEC_U32(
                submit_compute_exec_failure_range_clean_covered[index],
                SubmitComputeExecFailureRangeCleanCovered[index]);
        }
        for (uint32_t index = 0u; index < 2u; index++)
            AGXW_COPY_EXEC_U32(
                submit_compute_exec_failure_cdm_words[index],
                SubmitComputeExecFailureCdmWords[index]);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_PIPELINE_WORDS; index++)
            AGXW_COPY_EXEC_U32(
                submit_compute_exec_failure_pipeline_words[index],
                SubmitComputeExecFailurePipelineWords[index]);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_CODE_WORDS; index++) {
            AGXW_COPY_EXEC_U32(
                submit_compute_exec_failure_code_words[index],
                SubmitComputeExecFailureCodeWords[index]);
            AGXW_COPY_EXEC_U32(
                submit_compute_exec_failure_post_words[index],
                SubmitComputeExecFailurePostWords[index]);
        }
#undef AGXW_COPY_EXEC_U64
#undef AGXW_COPY_EXEC_S32
#undef AGXW_COPY_EXEC_U32
#define AGXW_COPY_DISPLAY_STAGE(Field, Global)                           \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Global, 0, 0)
        AGXW_COPY_DISPLAY_STAGE(
            display_ring_worker_wake_ticks, AppleDisplayRingWorkerWakeTicks);
        AGXW_COPY_DISPLAY_STAGE(
            display_ring_worker_wake_count, AppleDisplayRingWorkerWakeCount);
        AGXW_COPY_DISPLAY_STAGE(
            display_ring_worker_wake_max_ticks,
            AppleDisplayRingWorkerWakeMax);
        AGXW_COPY_DISPLAY_STAGE(
            display_ring_worker_wake_present,
            AppleDisplayRingWorkerWakeSource[APPLE_DISPLAY_RING_WAKE_PRESENT]);
        AGXW_COPY_DISPLAY_STAGE(
            display_ring_worker_wake_dpc,
            AppleDisplayRingWorkerWakeSource[APPLE_DISPLAY_RING_WAKE_DPC]);
        AGXW_COPY_DISPLAY_STAGE(
            display_ring_worker_wake_watchdog,
            AppleDisplayRingWorkerWakeSource[
                APPLE_DISPLAY_RING_WAKE_WATCHDOG]);
        AGXW_COPY_DISPLAY_STAGE(
            display_swap_a407_ack_ticks, AppleDisplaySwapA407AckTicks);
        AGXW_COPY_DISPLAY_STAGE(
            display_swap_a407_ack_count, AppleDisplaySwapA407AckCount);
        AGXW_COPY_DISPLAY_STAGE(
            display_swap_a407_ack_max_ticks, AppleDisplaySwapA407AckMax);
        AGXW_COPY_DISPLAY_STAGE(
            display_swap_a408_ack_ticks, AppleDisplaySwapA408AckTicks);
        AGXW_COPY_DISPLAY_STAGE(
            display_swap_a408_ack_count, AppleDisplaySwapA408AckCount);
        AGXW_COPY_DISPLAY_STAGE(
            display_swap_a408_ack_max_ticks, AppleDisplaySwapA408AckMax);
        AGXW_COPY_DISPLAY_STAGE(
            display_swap_d589_ticks, AppleDisplaySwapD589Ticks);
        AGXW_COPY_DISPLAY_STAGE(
            display_swap_d589_count, AppleDisplaySwapD589Count);
        AGXW_COPY_DISPLAY_STAGE(
            display_swap_d589_max_ticks, AppleDisplaySwapD589Max);
#undef AGXW_COPY_DISPLAY_STAGE
        diagnostics.submit_scratch_hit_count =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->SubmitScratchHitCount, 0, 0);
        diagnostics.submit_scratch_miss_count =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->SubmitScratchMissCount, 0, 0);
        diagnostics.display_seed_count =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplaySeedCount, 0, 0);
        diagnostics.display_seed_pages =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplaySeedPages, 0, 0);
        diagnostics.display_seed_failure_count =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplaySeedFailureCount, 0, 0);
        diagnostics.display_seed_policy =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->TunableDisplaySeedPolicy, 0, 0);
        diagnostics.allocation_shadow_gate_high_water =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationShadowGateHighWater, 0, 0);
        diagnostics.display_vsync_legacy_enabled =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayVsyncLegacyEnabled, 0, 0);
        diagnostics.display_vsync_mpo_enabled =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayVsyncMpoEnabled, 0, 0);
        diagnostics.display_vsync_mpo2_enabled =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayVsyncMpo2Enabled, 0, 0);
        diagnostics.queue_destroy_live_records =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyLiveRecords, 0, 0);
        diagnostics.queue_destroy_prepared_record =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyPreparedRecord, 0, 0);
        diagnostics.queue_destroy_pending_commands =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyPendingCommands, 0, 0);
        diagnostics.submit_walk_fail_site =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagWalkFailSite, 0, 0);
        diagnostics.submit_walk_fail_vm =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagWalkFailVm, 0, 0);
        diagnostics.submit_walk_fail_va_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagWalkFailVaLow, 0, 0);
        diagnostics.display_blt_flip_queued =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayBltFlipQueuedCount, 0, 0);
        diagnostics.display_blt_flip_no_slot =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayBltFlipNoSlotCount, 0, 0);
        diagnostics.display_blt_flip_refused =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayBltFlipRefusedCount, 0, 0);
        diagnostics.alias_byte_or =
            (uint32_t)InterlockedCompareExchange(&Adapter->AliasByteOr, 0, 0);
        diagnostics.alias_pages_sampled =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AliasPagesSampled, 0, 0);
        diagnostics.alias_pages_nonzero =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AliasPagesNonZero, 0, 0);
        diagnostics.alias_refresh_ok =
            (uint32_t)InterlockedCompareExchange(&Adapter->AliasRefreshOk, 0, 0);
        diagnostics.alias_refresh_skipped_dirty =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AliasRefreshSkippedDirty, 0, 0);
        diagnostics.alias_refresh_failed =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AliasRefreshFailed, 0, 0);
        diagnostics.flip_alloc_width =
            (uint32_t)InterlockedCompareExchange(&Adapter->FlipAllocWidth, 0, 0);
        diagnostics.flip_alloc_height =
            (uint32_t)InterlockedCompareExchange(&Adapter->FlipAllocHeight, 0, 0);
        diagnostics.flip_alloc_format =
            (uint32_t)InterlockedCompareExchange(&Adapter->FlipAllocFormat, 0, 0);
        diagnostics.flip_alloc_size_low =
            (uint32_t)InterlockedCompareExchange(&Adapter->FlipAllocSizeLow, 0, 0);
        diagnostics.flip_alloc_size_high =
            (uint32_t)InterlockedCompareExchange(&Adapter->FlipAllocSizeHigh, 0, 0);
        diagnostics.display_compat_copy_skipped =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayCompatCopySkippedCount, 0, 0);
        diagnostics.cdd_vm_translate_mask =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CddVmTranslateMask, 0, 0);
        diagnostics.cdd_vm_content_mask =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CddVmContentMask, 0, 0);
        diagnostics.cdd_vm_used =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CddVmSweepUsedVm, 0, 0);
        diagnostics.display_scanout_fallback_backed =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutFallbackBacked, 0, 0);
        diagnostics.display_fallback_resync_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayFallbackResyncCount, 0, 0);
        diagnostics.display_fallback_resync_failures =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayFallbackResyncFailures, 0, 0);
        diagnostics.flip_alloc_shadow_pages =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FlipAllocShadowPages, 0, 0);
        diagnostics.alias_mirror_byte_or =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AliasMirrorByteOr, 0, 0);
        diagnostics.mpo_check_count =
            (uint32_t)InterlockedCompareExchange(&Adapter->MpoCheckCount, 0, 0);
        diagnostics.mpo_check_supported_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MpoCheckSupportedCount, 0, 0);
        diagnostics.mpo_check_last_reject =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MpoCheckLastReject, 0, 0);
        diagnostics.mpo_set_address_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MpoSetAddressCount, 0, 0);
        /* v89: base-revision MPO reachability plus the scanned pitch. */
        diagnostics.mpo_check21_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MpoCheck21Count, 0, 0);
        diagnostics.mpo_set_address21_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MpoSetAddress21Count, 0, 0);
        diagnostics.display_scanout_stride =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutLastStride, 0, 0);
        diagnostics.reserved_v89_tail =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayMpoTypedNotifyCount, 0, 0);
        /* v90: flip policy + interrupt-control evidence. */
        diagnostics.mpo_flip_policy =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->TunableMpoAllowFlip, 0, 0);
        diagnostics.control_interrupt_last_type =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ControlInterruptLastType, 0, 0);
        diagnostics.control_interrupt_last_enable =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ControlInterruptLastEnable, 0, 0);
        diagnostics.control_interrupt_refused_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ControlInterruptRefusedCount, 0, 0);
        diagnostics.control_interrupt_vsync_disable_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ControlInterruptVsyncDisableCount, 0, 0);
        diagnostics.reserved_v90_tail =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayMpoTypedNotifyFailureCount, 0, 0);
        /* v91: CDD alias-map failure locus.  The scanout_base_* fields are
         * filled by AgxwDiagScanoutFullScan (Memory.c) from the retained
         * reference list itself, under the same lock that guards it. */
        diagnostics.cdd_alias_map_fail_page =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CddAliasMapFailPage, 0, 0);
        diagnostics.cdd_alias_map_fail_site =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CddAliasMapFailSite, 0, 0);
        /* v92: CreateAllocation scanout-candidate census -- the kmd-side
         * fingerprint of the user-mode surface-export fix. */
        diagnostics.create_shareable_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CreateShareableCount, 0, 0);
        diagnostics.create_scanout_candidate_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CreateScanoutCandidateCount, 0, 0);
        diagnostics.create_scanout_donor_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CreateScanoutDonorCount, 0, 0);
        diagnostics.create_adopt_content_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CreateAdoptContentCount, 0, 0);
        diagnostics.create_primary_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CreatePrimaryCount, 0, 0);
        diagnostics.reserved_v92_tail = 0u;
        /* v93: the fourth alias-map NULL cause. */
        diagnostics.alias_map_null_unbound =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AliasMapNullUnbound, 0, 0);
        diagnostics.reserved_v93_tail = 0u;
        /* v94: adoption-chain discriminators. */
        diagnostics.create_scanout_donor_attempts =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CreateScanoutDonorAttemptCount, 0, 0);
        diagnostics.create_adopt_attempts =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CreateAdoptAttemptCount, 0, 0);
        diagnostics.backing_pool_donor_reserve_pages =
            (uint32_t)AGXW_BACKING_POOL_DONOR_RESERVE_PAGES;
        diagnostics.backing_pool_spill_reserve_refusals =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->BackingPoolSpillReserveRefusals, 0, 0);
        {
            LONG64 reportedPa = InterlockedCompareExchange64(
                &Adapter->DisplayFlipReportedScanoutPa, 0, 0);
            diagnostics.flip_reported_pa_low =
                (uint32_t)(uint64_t)reportedPa;
            diagnostics.flip_reported_pa_high =
                (uint32_t)((uint64_t)reportedPa >> 32);
        }
        diagnostics.display_scanout_reference_kind =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutReferenceKind, 0, 0);
        diagnostics.fullscreen_render_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FullscreenRenderCount, 0, 0);
        diagnostics.fullscreen_render_generation =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FullscreenRenderGeneration, 0, 0);
        diagnostics.fullscreen_render_width =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FullscreenRenderWidth, 0, 0);
        diagnostics.fullscreen_render_height =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FullscreenRenderHeight, 0, 0);
        diagnostics.fullscreen_render_target_dva_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FullscreenRenderTargetDvaLow, 0, 0);
        diagnostics.fullscreen_render_target_dva_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FullscreenRenderTargetDvaHigh, 0, 0);
        diagnostics.fullscreen_render_target_pa_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FullscreenRenderTargetPaLow, 0, 0);
        diagnostics.fullscreen_render_target_pa_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FullscreenRenderTargetPaHigh, 0, 0);
        diagnostics.fullscreen_render_target_walk_status =
            InterlockedCompareExchange(
                &Adapter->FullscreenRenderTargetWalkStatus, 0, 0);
        diagnostics.fullscreen_render_event_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FullscreenRenderEventCount, 0, 0);
        diagnostics.reserved_v96_render = 0u;
        RtlCopyMemory(
            diagnostics.fullscreen_render_events,
            Adapter->FullscreenRenderEvents,
            sizeof(diagnostics.fullscreen_render_events));
        diagnostics.scanout_event_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ScanoutEventCount, 0, 0);
        diagnostics.reserved_v96_scanout = 0u;
        RtlCopyMemory(
            diagnostics.scanout_events, Adapter->ScanoutEvents,
            sizeof(diagnostics.scanout_events));
        diagnostics.scanout_writeback_sample_pages =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ScanoutWritebackSamplePages, 0, 0);
        diagnostics.scanout_writeback_nonzero_pages =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ScanoutWritebackNonzeroPages, 0, 0);
        diagnostics.scanout_writeback_byte_or =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ScanoutWritebackByteOr, 0, 0);
        diagnostics.scanout_writeback_last_page_or =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ScanoutWritebackLastPageOr, 0, 0);
        diagnostics.mailbox_drain_fail_status =
            InterlockedCompareExchange(
                &Adapter->MailboxDrainFailStatus, 0, 0);
        diagnostics.completion_drain_not_ready_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionDrainNotReadyCount, 0, 0);
        diagnostics.completion_drain_not_ready_streak =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionDrainNotReadyStreak, 0, 0);
        /* Publish where fw_status physically lives so the hypervisor can read
         * the firmware's own progress state while the adapter is wedged --
         * at which point this diagnostics path itself can no longer answer.
         * See the contract comment on firmware_status_physical. */
        /* Copy the LATCHED address; see AGXW_ADAPTER.FirmwareStatusPhysicalLatched.
         * Recomputing here fails on the recovery path because InitdataPublished
         * is already cleared by then. */
        diagnostics.firmware_status_physical =
            Adapter->FirmwareStatusPhysicalLatched;
        diagnostics.firmware_status_physical_reason =
            (Adapter->FirmwareStatusPhysicalLatched != 0ull) ? 0u : 9u;
        /* Read-only snapshot of the firmware's half of the UAT PPL handoff.
         * Never takes the Dekker lock: this runs on the TDR/diagnostics path,
         * where blocking on a firmware that is already not responding would
         * turn a diagnostic into a second hang. Torn reads are acceptable for
         * a census; a stuck slot stays stuck. */
        diagnostics.uat_handoff_flush_first_index = 0xffffffffu;
        if (Adapter->UatHandoff != NULL &&
            Adapter->UatHandoffLength >=
                sizeof(struct ntasi_agx_uat_handoff)) {
            volatile struct ntasi_agx_uat_handoff *handoff =
                Adapter->UatHandoff;
            uint32_t slot;

            diagnostics.uat_handoff_magic_fw_ok =
                handoff->magic_fw == NTASI_AGX_UAT_PPL_MAGIC ? 1u : 0u;
            diagnostics.uat_handoff_cur_slot = handoff->cur_slot;
            for (slot = 0u; slot <= NTASI_AGX_UAT_NUM_CONTEXTS; slot++) {
                uint64_t state = handoff->flush[slot].state;

                if (state == 0u)
                    continue;
                diagnostics.uat_handoff_flush_pending_count++;
                if (diagnostics.uat_handoff_flush_first_index == 0xffffffffu) {
                    diagnostics.uat_handoff_flush_first_index = slot;
                    diagnostics.uat_handoff_flush_first_state =
                        (uint32_t)state;
                }
            }
        }
        diagnostics.tdr_fence_census_outstanding =
            AgxwDiagRead32(&Adapter->TdrFenceCensusOutstanding);
        diagnostics.tdr_fence_census_notify_in_progress =
            AgxwDiagRead32(&Adapter->TdrFenceCensusNotifyInProgress);
        diagnostics.tdr_fence_census_oldest_slot =
            AgxwDiagRead32(&Adapter->TdrFenceCensusOldestSlot);
        diagnostics.tdr_fence_census_oldest_fence =
            AgxwDiagRead32(&Adapter->TdrFenceCensusOldestFence);
        diagnostics.tdr_fence_census_oldest_queue =
            AgxwDiagRead32(&Adapter->TdrFenceCensusOldestQueue);
        diagnostics.tdr_fence_census_oldest_token_low =
            AgxwDiagRead32(&Adapter->TdrFenceCensusOldestTokenLow);
        diagnostics.tdr_fence_census_oldest_token_high =
            AgxwDiagRead32(&Adapter->TdrFenceCensusOldestTokenHigh);
        diagnostics.resubmission_completed_count =
            AgxwDiagRead32(&Adapter->ResubmissionCompletedCount);
        diagnostics.resubmission_last_fence =
            AgxwDiagRead32(&Adapter->ResubmissionLastFence);
        diagnostics.write_set_fault_count =
            AgxwDiagRead32(&Adapter->WriteSetFaultCount);
        diagnostics.write_set_fault_last_flags =
            AgxwDiagRead32(&Adapter->WriteSetFaultLastFlags);
        diagnostics.gate_fault_count =
            AgxwDiagRead32(&Adapter->GateFaultCount);
        diagnostics.paging_unexpected_node_count =
            AgxwDiagRead32(&Adapter->PagingUnexpectedNodeCount);
        diagnostics.paging_unexpected_node_last =
            AgxwDiagRead32(&Adapter->PagingUnexpectedNodeLast);
        diagnostics.paging_unexpected_engine_last =
            AgxwDiagRead32(&Adapter->PagingUnexpectedEngineLast);
        diagnostics.legacy_unexpected_shape_count =
            AgxwDiagRead32(&Adapter->LegacyUnexpectedShapeCount);
        diagnostics.legacy_unexpected_shape_flags =
            AgxwDiagRead32(&Adapter->LegacyUnexpectedShapeFlags);
        diagnostics.legacy_unexpected_shape_fence =
            AgxwDiagRead32(&Adapter->LegacyUnexpectedShapeFence);
        diagnostics.completion_fault_reports =
            AgxwDiagRead32(&Adapter->CompletionFaultReports);
        diagnostics.completion_first_fault_fence =
            AgxwDiagRead32(&Adapter->CompletionFirstFaultFence);
        diagnostics.completion_first_fault_reason =
            AgxwDiagRead32(&Adapter->CompletionFirstFaultReason);
        diagnostics.preempt_command_count =
            AgxwDiagRead32(&Adapter->PreemptCommandCount);
        diagnostics.preempt_last_fence =
            AgxwDiagRead32(&Adapter->PreemptLastFence);
        diagnostics.preempt_enqueue_refused =
            AgxwDiagRead32(&Adapter->PreemptEnqueueRefused);
        diagnostics.tdr_preempt_depth =
            AgxwDiagRead32(&Adapter->TdrPreemptDepth);
        diagnostics.tdr_preempt_head_fence =
            AgxwDiagRead32(&Adapter->TdrPreemptHeadFence);
        diagnostics.query_engine_status_count =
            AgxwDiagRead32(&Adapter->QueryEngineStatusCount);
        diagnostics.query_engine_status_last_responsive =
            AgxwDiagRead32(&Adapter->QueryEngineStatusLastResponsive);
        diagnostics.preempt_immediate_attempts =
            AgxwDiagRead32(&Adapter->PreemptImmediateAttempts);
        diagnostics.preempt_immediate_can_acknowledge =
            AgxwDiagRead32(&Adapter->PreemptImmediateCanAcknowledge);
        diagnostics.preempt_immediate_irql =
            AgxwDiagRead32(&Adapter->PreemptImmediateIrql);
        diagnostics.preempt_immediate_accepted =
            AgxwDiagRead32(&Adapter->PreemptImmediateAccepted);
        diagnostics.preempt_immediate_publishing =
            AgxwDiagRead32(&Adapter->PreemptImmediatePublishing);
        diagnostics.preempt_immediate_legacy_depth =
            AgxwDiagRead32(&Adapter->PreemptImmediateLegacyDepth);
        diagnostics.preempt_immediate_drain_busy =
            AgxwDiagRead32(&Adapter->PreemptImmediateDrainBusy);
        diagnostics.preempt_immediate_sync_attempts =
            AgxwDiagRead32(&Adapter->PreemptImmediateSyncAttempts);
        diagnostics.preempt_immediate_sync_status =
            AgxwDiagRead32(&Adapter->PreemptImmediateSyncStatus);
        diagnostics.preempt_immediate_callback_result =
            AgxwDiagRead32(&Adapter->PreemptImmediateCallbackResult);
        diagnostics.preempt_immediate_notified =
            AgxwDiagRead32(&Adapter->PreemptImmediateNotified);
        diagnostics.preempt_immediate_pop_failures =
            AgxwDiagRead32(&Adapter->PreemptImmediatePopFailures);
        diagnostics.preempt_deferred_attempts =
            AgxwDiagRead32(&Adapter->PreemptDeferredAttempts);
        diagnostics.preempt_deferred_can_acknowledge =
            AgxwDiagRead32(&Adapter->PreemptDeferredCanAcknowledge);
        diagnostics.preempt_deferred_sync_status =
            AgxwDiagRead32(&Adapter->PreemptDeferredSyncStatus);
        diagnostics.preempt_deferred_successes =
            AgxwDiagRead32(&Adapter->PreemptDeferredSuccesses);
        diagnostics.completion_post_notify_marked =
            AgxwDiagRead32(&Adapter->CompletionPostNotifyMarked);
        diagnostics.completion_post_notify_resume_attempts =
            AgxwDiagRead32(&Adapter->CompletionPostNotifyResumeAttempts);
        diagnostics.completion_post_notify_retire_failures =
            AgxwDiagRead32(&Adapter->CompletionPostNotifyRetireFailures);
        diagnostics.completion_post_notify_retire_status =
            AgxwDiagRead32(&Adapter->CompletionPostNotifyRetireStatus);
        diagnostics.legacy_notify_enqueued =
            AgxwDiagRead32(&Adapter->LegacyNotifyEnqueued);
        diagnostics.legacy_notify_refused =
            AgxwDiagRead32(&Adapter->LegacyNotifyRefused);
        diagnostics.tdr_legacy_notify_depth =
            AgxwDiagRead32(&Adapter->TdrLegacyNotifyDepth);
        diagnostics.tdr_legacy_notify_head_fence =
            AgxwDiagRead32(&Adapter->TdrLegacyNotifyHeadFence);
        diagnostics.kick_send_attempts =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->KickSendAttempts, 0, 0);
        diagnostics.kick_send_timeouts =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->KickSendTimeouts, 0, 0);
        diagnostics.kick_send_failures =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->KickSendFailures, 0, 0);
        diagnostics.kick_send_not_ready =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->KickSendNotReady, 0, 0);
        diagnostics.mailbox_poisoned =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MailboxPoisoned, 0, 0);
        diagnostics.mailbox_overflow =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MailboxOverflow, 0, 0);
        diagnostics.firmware_down_first_site =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FirmwareDownFirstSite, 0, 0);
        diagnostics.firmware_down_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->FirmwareDownCount, 0, 0);
        diagnostics.create_allocation_entry_reason =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CreateAllocationEntryReason, 0, 0);
        diagnostics.submit_advisory_unmapped_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagAdvisoryUnmappedCount, 0, 0);
        diagnostics.submit_walk_fail_va_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagWalkFailVaHigh, 0, 0);
        diagnostics.queue_destroy_pending_events =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyPendingEvents, 0, 0);
        diagnostics.submit_ddi_flags =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFlags, 0, 0);
        diagnostics.submit_ddi_node =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiNode, 0, 0);
        diagnostics.submit_ddi_engine =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiEngine, 0, 0);
        diagnostics.submit_ddi_dma_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiDmaSize, 0, 0);
        diagnostics.submit_ddi_umd_private_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiUmdPrivateSize, 0, 0);
        diagnostics.submit_ddi_private_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiPrivateSize, 0, 0);
        diagnostics.submit_ddi_va_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiVaLow, 0, 0);
        diagnostics.submit_ddi_va_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiVaHigh, 0, 0);
        diagnostics.submit_ddi_context_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiContextLow, 0, 0);
        diagnostics.submit_ddi_context_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiContextHigh, 0, 0);
        diagnostics.legacy_submit_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagEntryCount, 0, 0);
        diagnostics.legacy_submit_flags =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagFlags, 0, 0);
        diagnostics.legacy_submit_node =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagNode, 0, 0);
        diagnostics.legacy_submit_engine =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagEngine, 0, 0);
        diagnostics.legacy_submit_segment =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagSegment, 0, 0);
        diagnostics.legacy_submit_dma_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagDmaSize, 0, 0);
        diagnostics.legacy_submit_start =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagStart, 0, 0);
        diagnostics.legacy_submit_end =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagEnd, 0, 0);
        diagnostics.legacy_submit_private_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagPrivateSize, 0, 0);
        diagnostics.legacy_submit_private_start =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagPrivateStart, 0, 0);
        diagnostics.legacy_submit_private_end =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagPrivateEnd, 0, 0);
        diagnostics.legacy_submit_va_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagVaLow, 0, 0);
        diagnostics.legacy_submit_va_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagVaHigh, 0, 0);
        diagnostics.legacy_submit_physical_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagPhysicalLow, 0, 0);
        diagnostics.legacy_submit_physical_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagPhysicalHigh, 0, 0);
        diagnostics.legacy_submit_context_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagContextLow, 0, 0);
        diagnostics.legacy_submit_context_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagContextHigh, 0, 0);
        diagnostics.legacy_submit_fence =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagFence, 0, 0);
        diagnostics.submit_dma_vm_id =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaVmId, 0, 0);
        diagnostics.submit_dma_fetch_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagDmaFetchStatus, 0, 0);
        diagnostics.submit_dma_walk_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagDmaWalkStatus, 0, 0);
        diagnostics.submit_dma_path_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagDmaPathStatus, 0, 0);
        diagnostics.submit_dma_failure_va_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaFailureVaLow, 0, 0);
        diagnostics.submit_dma_failure_va_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaFailureVaHigh, 0, 0);
        diagnostics.submit_dma_ttbr0_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaTtbr0Low, 0, 0);
        diagnostics.submit_dma_ttbr0_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaTtbr0High, 0, 0);
        diagnostics.submit_dma_ttbr1_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaTtbr1Low, 0, 0);
        diagnostics.submit_dma_ttbr1_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaTtbr1High, 0, 0);
        diagnostics.submit_dma_path_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaPathCount, 0, 0);
        for (uint32_t index = 0u; index < 3u; index++) {
            diagnostics.submit_dma_path_pa_low[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagDmaPathPaLow[index], 0, 0);
            diagnostics.submit_dma_path_pa_high[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagDmaPathPaHigh[index], 0, 0);
            diagnostics.submit_dma_path_value_low[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagDmaPathValueLow[index], 0, 0);
            diagnostics.submit_dma_path_value_high[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagDmaPathValueHigh[index], 0, 0);
        }
        diagnostics.submit_transport_attempts =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitTransportAttempts, 0, 0);
        diagnostics.submit_transport_status = InterlockedCompareExchange(
            &Adapter->SubmitTransportStatus, 0, 0);
        diagnostics.submit_transport_committed =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitTransportCommitted, 0, 0);
        diagnostics.submit_transport_irreversible =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitTransportIrreversible, 0, 0);
        diagnostics.submit_terminal_faulted =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitTerminalFaulted, 0, 0);
        diagnostics.submit_publish_status = InterlockedCompareExchange(
            &Adapter->SubmitPublishStatus, 0, 0);
        diagnostics.completion_notify_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifyCount, 0, 0);
        diagnostics.completion_notify_succeeded =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifySucceeded, 0, 0);
        diagnostics.completion_notify_fault =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifyFault, 0, 0);
        diagnostics.completion_notify_fence =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifyFence, 0, 0);
        diagnostics.completion_notify_interrupt_type =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifyInterruptType, 0, 0);
        diagnostics.completion_notify_page_fault_flags =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifyPageFaultFlags, 0, 0);
        diagnostics.completion_notify_status = InterlockedCompareExchange(
            &Adapter->CompletionNotifyStatus, 0, 0);
        diagnostics.tdr_deferred_abandon =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->TdrDeferredAbandon, 0, 0);
        diagnostics.completion_message_endpoint =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionMessageEndpoint, 0, 0);
        diagnostics.completion_message_payload_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionMessagePayloadLow, 0, 0);
        diagnostics.completion_message_payload_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionMessagePayloadHigh, 0, 0);
        diagnostics.completion_event_prepare_result =
            InterlockedCompareExchange(
                &Adapter->CompletionEventPrepareResult, 0, 0);
        diagnostics.completion_event_kind =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventKind, 0, 0);
        diagnostics.completion_event_timeout_counter =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventTimeoutCounter, 0, 0);
        diagnostics.completion_event_timeout_unk =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventTimeoutUnk, 0, 0);
        diagnostics.completion_event_timeout_slot =
            InterlockedCompareExchange(
                &Adapter->CompletionEventTimeoutSlot, 0, 0);
        diagnostics.completion_event_before_rptr =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventBeforeRptr, 0, 0);
        diagnostics.completion_event_before_wptr =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventBeforeWptr, 0, 0);
        diagnostics.completion_event_action_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventActionCount, 0, 0);
        diagnostics.completion_event_action_token_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventActionTokenLow, 0, 0);
        diagnostics.completion_event_action_token_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventActionTokenHigh, 0, 0);
        diagnostics.completion_progress_status =
            InterlockedCompareExchange(
                &Adapter->CompletionProgressStatus, 0, 0);
        diagnostics.completion_progress_queue_id =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionProgressQueueId, 0, 0);
        diagnostics.completion_progress_queue_generation =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionProgressQueueGeneration, 0, 0);
        diagnostics.completion_progress_priority =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionProgressPriority, 0, 0);
        for (uint32_t index = 0u;
             index < NTASI_AGX_QUEUE_PIPE_COUNT; index++) {
            diagnostics.completion_pipe_channel_rptr[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->CompletionPipeChannelRptr[index], 0, 0);
            diagnostics.completion_pipe_channel_wptr[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->CompletionPipeChannelWptr[index], 0, 0);
            diagnostics.completion_work_queue_doneptr[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->CompletionWorkQueueDoneptr[index], 0, 0);
            diagnostics.completion_work_queue_rptr[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->CompletionWorkQueueRptr[index], 0, 0);
            diagnostics.completion_work_queue_wptr[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->CompletionWorkQueueWptr[index], 0, 0);
        }
        diagnostics.submit_compute_helper_binary =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeHelperBinary, 0, 0);
        diagnostics.submit_compute_helper_cfg =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeHelperCfg, 0, 0);
        diagnostics.submit_compute_sampler_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeSamplerCount, 0, 0);
        diagnostics.submit_compute_helper_data_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeHelperDataLow, 0, 0);
        diagnostics.submit_compute_helper_data_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeHelperDataHigh, 0, 0);
        diagnostics.submit_compute_sampler_heap_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeSamplerHeapLow, 0, 0);
        diagnostics.submit_compute_sampler_heap_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeSamplerHeapHigh, 0, 0);
        diagnostics.submit_compute_shader_dva_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeShaderDvaLow, 0, 0);
        diagnostics.submit_compute_shader_dva_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeShaderDvaHigh, 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_POINTER_COUNT; index++) {
            diagnostics.submit_compute_pointer_dva_low[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputePointerDvaLow[index], 0, 0);
            diagnostics.submit_compute_pointer_dva_high[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputePointerDvaHigh[index], 0, 0);
            diagnostics.submit_compute_pointer_walk_status[index] =
                InterlockedCompareExchange(
                    &Adapter->SubmitComputePointerWalkStatus[index], 0, 0);
            diagnostics.submit_compute_pointer_physical_low[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputePointerPhysicalLow[index], 0, 0);
            diagnostics.submit_compute_pointer_physical_high[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputePointerPhysicalHigh[index], 0, 0);
        }
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS; index++)
            diagnostics.submit_compute_work_head[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputeWorkHead[index], 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS; index++)
            diagnostics.submit_compute_work_tail[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputeWorkTail[index], 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_WORK_META_WORDS; index++)
            diagnostics.submit_compute_work_meta[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputeWorkMeta[index], 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS; index++)
            diagnostics.submit_compute_micro_head[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputeMicroHead[index], 0, 0);
        diagnostics.submit_compute_pipeline_copy_status =
            InterlockedCompareExchange(
                &Adapter->SubmitComputePipelineCopyStatus, 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_PIPELINE_WORDS; index++)
            diagnostics.submit_compute_pipeline_word[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputePipelineWord[index], 0, 0);
        diagnostics.submit_compute_code_offset =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeOffset, 0, 0);
        diagnostics.submit_compute_code_dva_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeDvaLow, 0, 0);
        diagnostics.submit_compute_code_dva_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeDvaHigh, 0, 0);
        diagnostics.submit_compute_code_walk_status =
            InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeWalkStatus, 0, 0);
        diagnostics.submit_compute_code_physical_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodePhysicalLow, 0, 0);
        diagnostics.submit_compute_code_physical_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodePhysicalHigh, 0, 0);
        diagnostics.submit_compute_code_copy_status =
            InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeCopyStatus, 0, 0);
        diagnostics.submit_compute_code_nonzero_words =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeNonzeroWords, 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_CODE_WORDS; index++)
            diagnostics.submit_compute_code_word[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputeCodeWord[index], 0, 0);
        diagnostics.context_destroy_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ContextDestroyEntryCount, 0, 0);
        diagnostics.context_destroy_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ContextDestroySuccessCount, 0, 0);
        diagnostics.context_destroy_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ContextDestroyFailureCount, 0, 0);
        diagnostics.context_destroy_last_status = InterlockedCompareExchange(
            &Adapter->ContextDestroyLastStatus, 0, 0);
        diagnostics.context_destroy_last_backend_status =
            InterlockedCompareExchange(
                &Adapter->ContextDestroyLastBackendStatus, 0, 0);
        diagnostics.context_destroy_last_result = InterlockedCompareExchange(
            &Adapter->ContextDestroyLastResult, 0, 0);
        diagnostics.device_destroy_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DeviceDestroyEntryCount, 0, 0);
        diagnostics.device_destroy_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DeviceDestroySuccessCount, 0, 0);
        diagnostics.device_destroy_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DeviceDestroyFailureCount, 0, 0);
        diagnostics.device_destroy_last_status = InterlockedCompareExchange(
            &Adapter->DeviceDestroyLastStatus, 0, 0);
        diagnostics.device_destroy_last_detail =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DeviceDestroyLastDetail, 0, 0);
        diagnostics.device_destroy_last_vm_result =
            InterlockedCompareExchange(
                &Adapter->DeviceDestroyLastVmResult, 0, 0);
        diagnostics.device_destroy_last_backend_status =
            InterlockedCompareExchange(
                &Adapter->DeviceDestroyLastBackendStatus, 0, 0);
        diagnostics.process_destroy_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ProcessDestroyEntryCount, 0, 0);
        diagnostics.process_destroy_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ProcessDestroySuccessCount, 0, 0);
        diagnostics.process_destroy_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ProcessDestroyFailureCount, 0, 0);
        diagnostics.process_destroy_last_status =
            InterlockedCompareExchange(
                &Adapter->ProcessDestroyLastStatus, 0, 0);
        diagnostics.process_destroy_last_detail =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ProcessDestroyLastDetail, 0, 0);
        diagnostics.vm_live_count = Adapter->VmTable.live_count;
        diagnostics.context_live_count = Adapter->ContextTable.live_count;
        diagnostics.queue_destroy_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyEntryCount, 0, 0);
        diagnostics.queue_destroy_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroySuccessCount, 0, 0);
        diagnostics.queue_destroy_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyFailureCount, 0, 0);
        diagnostics.queue_destroy_last_context_id =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyLastContextId, 0, 0);
        diagnostics.queue_destroy_last_stage =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyLastStage, 0, 0);
        diagnostics.queue_destroy_last_status = InterlockedCompareExchange(
            &Adapter->QueueDestroyLastStatus, 0, 0);
#define AGXW_COPY_RENDER_U32(Field, Member)                              \
        diagnostics.Field = AgxwDiagRead32(&Adapter->Member)
        AGXW_COPY_RENDER_U32(render_generation, SubmitRenderGeneration);
        AGXW_COPY_RENDER_U32(render_vm_id, SubmitRenderVmId);
        AGXW_COPY_RENDER_U32(render_queue_id, SubmitRenderQueueId);
        AGXW_COPY_RENDER_U32(render_pipe_mask, SubmitRenderPipeMask);
        for (uint32_t index = 0u; index < 3u; index++) {
            diagnostics.render_event_slot[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderEventSlot[index]);
            diagnostics.render_start_stamp[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderStartStamp[index]);
            diagnostics.render_target_stamp[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderTargetStamp[index]);
        }
        AGXW_COPY_RENDER_U32(render_flags, SubmitRenderFlags);
        AGXW_COPY_RENDER_U32(
            render_isp_zls_pixels, SubmitRenderIspZlsPixels);
        AGXW_COPY_RENDER_U32(render_vdm_base_low, SubmitRenderVdmBaseLow);
        AGXW_COPY_RENDER_U32(render_vdm_base_high, SubmitRenderVdmBaseHigh);
        AGXW_COPY_RENDER_U32(
            render_vertex_helper_binary, SubmitRenderVertexHelperBinary);
        AGXW_COPY_RENDER_U32(
            render_vertex_helper_cfg, SubmitRenderVertexHelperCfg);
        AGXW_COPY_RENDER_U32(
            render_vertex_helper_data_low,
            SubmitRenderVertexHelperDataLow);
        AGXW_COPY_RENDER_U32(
            render_vertex_helper_data_high,
            SubmitRenderVertexHelperDataHigh);
        AGXW_COPY_RENDER_U32(
            render_fragment_helper_binary,
            SubmitRenderFragmentHelperBinary);
        AGXW_COPY_RENDER_U32(
            render_fragment_helper_cfg, SubmitRenderFragmentHelperCfg);
        AGXW_COPY_RENDER_U32(
            render_fragment_helper_data_low,
            SubmitRenderFragmentHelperDataLow);
        AGXW_COPY_RENDER_U32(
            render_fragment_helper_data_high,
            SubmitRenderFragmentHelperDataHigh);
        AGXW_COPY_RENDER_U32(render_bg_usc, SubmitRenderBgUsc);
        AGXW_COPY_RENDER_U32(render_bg_rsrc_spec, SubmitRenderBgRsrcSpec);
        AGXW_COPY_RENDER_U32(render_eot_usc, SubmitRenderEotUsc);
        AGXW_COPY_RENDER_U32(
            render_eot_rsrc_spec, SubmitRenderEotRsrcSpec);
        AGXW_COPY_RENDER_U32(
            render_partial_bg_usc, SubmitRenderPartialBgUsc);
        AGXW_COPY_RENDER_U32(
            render_partial_bg_rsrc_spec, SubmitRenderPartialBgRsrcSpec);
        AGXW_COPY_RENDER_U32(
            render_partial_eot_usc, SubmitRenderPartialEotUsc);
        AGXW_COPY_RENDER_U32(
            render_partial_eot_rsrc_spec, SubmitRenderPartialEotRsrcSpec);
        AGXW_COPY_RENDER_U32(
            render_depth_base_low, SubmitRenderDepthBaseLow);
        AGXW_COPY_RENDER_U32(
            render_depth_base_high, SubmitRenderDepthBaseHigh);
        AGXW_COPY_RENDER_U32(
            render_depth_stride, SubmitRenderDepthStride);
        AGXW_COPY_RENDER_U32(
            render_stencil_base_low, SubmitRenderStencilBaseLow);
        AGXW_COPY_RENDER_U32(
            render_stencil_base_high, SubmitRenderStencilBaseHigh);
        AGXW_COPY_RENDER_U32(
            render_stencil_stride, SubmitRenderStencilStride);
        AGXW_COPY_RENDER_U32(render_zls_ctrl_low, SubmitRenderZlsCtrlLow);
        AGXW_COPY_RENDER_U32(render_zls_ctrl_high, SubmitRenderZlsCtrlHigh);
        AGXW_COPY_RENDER_U32(render_width_px, SubmitRenderWidthPx);
        AGXW_COPY_RENDER_U32(render_height_px, SubmitRenderHeightPx);
        AGXW_COPY_RENDER_U32(render_layers, SubmitRenderLayers);
        AGXW_COPY_RENDER_U32(render_samples, SubmitRenderSamples);
        AGXW_COPY_RENDER_U32(
            render_sample_size_b, SubmitRenderSampleSizeB);
        AGXW_COPY_RENDER_U32(render_usc_base_low, SubmitRenderUscBaseLow);
        AGXW_COPY_RENDER_U32(render_usc_base_high, SubmitRenderUscBaseHigh);
        AGXW_COPY_RENDER_U32(
            render_tvb_block_count, SubmitRenderTvbBlockCount);
        AGXW_COPY_RENDER_U32(render_clustering, SubmitRenderClustering);
        AGXW_COPY_RENDER_U32(render_tile_count, SubmitRenderTileCount);
        AGXW_COPY_RENDER_U32(render_tiles_x, SubmitRenderTilesX);
        AGXW_COPY_RENDER_U32(render_tiles_y, SubmitRenderTilesY);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_POINTER_COUNT; index++) {
            diagnostics.render_pointer_dva_low[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPointerDvaLow[index]);
            diagnostics.render_pointer_dva_high[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPointerDvaHigh[index]);
            diagnostics.render_pointer_walk_status[index] =
                (int32_t)AgxwDiagRead32(
                    &Adapter->SubmitRenderPointerWalkStatus[index]);
            diagnostics.render_pointer_physical_low[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderPointerPhysicalLow[index]);
            diagnostics.render_pointer_physical_high[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderPointerPhysicalHigh[index]);
        }
        diagnostics.render_vdm_copy_status = (int32_t)AgxwDiagRead32(
            &Adapter->SubmitRenderVdmCopyStatus);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_VDM_WORDS; index++)
            diagnostics.render_vdm_word[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVdmWord[index]);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_ZERO_ROLE_COUNT; index++)
            diagnostics.render_zero_first_nonzero[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderZeroFirstNonzero[index]);
        AGXW_COPY_RENDER_U32(
            render_vertex_work_dva_low, SubmitRenderVertexWorkDvaLow);
        AGXW_COPY_RENDER_U32(
            render_vertex_work_dva_high, SubmitRenderVertexWorkDvaHigh);
        AGXW_COPY_RENDER_U32(
            render_fragment_work_dva_low, SubmitRenderFragmentWorkDvaLow);
        AGXW_COPY_RENDER_U32(
            render_fragment_work_dva_high, SubmitRenderFragmentWorkDvaHigh);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_WORK_HEAD_WORDS; index++) {
            diagnostics.render_vertex_work_head[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVertexWorkHead[index]);
            diagnostics.render_fragment_work_head[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderFragmentWorkHead[index]);
        }
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_MICRO_HEAD_WORDS; index++) {
            diagnostics.render_vertex_micro_head[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVertexMicroHead[index]);
            diagnostics.render_fragment_micro_head[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderFragmentMicroHead[index]);
        }
        for (uint32_t block = 0u;
             block < AGXW_RENDER_DIAG_BLOCK_COUNT; block++) {
            diagnostics.render_block_dva_low[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockDvaLow[block]);
            diagnostics.render_block_dva_high[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockDvaHigh[block]);
            diagnostics.render_block_walk_status[block] =
                (int32_t)AgxwDiagRead32(
                    &Adapter->SubmitRenderBlockWalkStatus[block]);
            diagnostics.render_block_physical_low[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockPhysicalLow[block]);
            diagnostics.render_block_physical_high[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockPhysicalHigh[block]);
            diagnostics.render_block_leaf_low[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockLeafLow[block]);
            diagnostics.render_block_leaf_high[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockLeafHigh[block]);
            diagnostics.render_block_copy_status[block] =
                (int32_t)AgxwDiagRead32(
                    &Adapter->SubmitRenderBlockCopyStatus[block]);
            diagnostics.render_block_declared_words[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockDeclaredWords[block]);
            for (uint32_t index = 0u;
                 index < AGXW_RENDER_DIAG_BLOCK_WORDS; index++)
                diagnostics.render_block_word[block][index] = AgxwDiagRead32(
                    &Adapter->SubmitRenderBlockWord[block][index]);
        }
        diagnostics.render_post_generation = AgxwDiagRead32(
            &Adapter->SubmitRenderPostGeneration);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_POST_ROLE_COUNT; index++) {
            diagnostics.render_post_size_low[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostSizeLow[index]);
            diagnostics.render_post_size_high[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostSizeHigh[index]);
            diagnostics.render_post_nonzero_words[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostNonzeroWords[index]);
            diagnostics.render_post_first_nonzero[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostFirstNonzero[index]);
            diagnostics.render_post_last_nonzero[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostLastNonzero[index]);
            diagnostics.render_post_xor[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostXor[index]);
            diagnostics.render_post_hash[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostHash[index]);
        }
        diagnostics.render_fragment_attachment_count = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentCount);
        diagnostics.render_fragment_attachment_dva_low = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentDvaLow);
        diagnostics.render_fragment_attachment_dva_high = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentDvaHigh);
        diagnostics.render_fragment_attachment_cache_lines = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentCacheLines);
        diagnostics.render_fragment_attachment_flags = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentFlags);
        diagnostics.render_fragment_attachment_walk_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderFragmentAttachmentWalkStatus);
        diagnostics.render_fragment_attachment_physical_low = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentPhysicalLow);
        diagnostics.render_fragment_attachment_physical_high = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentPhysicalHigh);
        diagnostics.render_fragment_attachment_leaf_low = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentLeafLow);
        diagnostics.render_fragment_attachment_leaf_high = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentLeafHigh);
        diagnostics.render_fragment_attachment_copy_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderFragmentAttachmentCopyStatus);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_ATTACHMENT_WORDS; index++) {
            diagnostics.render_fragment_attachment_word[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderFragmentAttachmentWord[index]);
        }
        AGXW_COPY_RENDER_U32(
            render_plan_command_index, SubmitRenderPlanCommandIndex);
        AGXW_COPY_RENDER_U32(
            render_plan_explicit_barrier_mask,
            SubmitRenderPlanExplicitBarrierMask);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_BARRIER_KIND_COUNT; index++) {
            diagnostics.render_plan_explicit_barrier_index[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderPlanExplicitBarrierIndex[index]);
            diagnostics.render_barrier_source_owner_queue[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceOwnerQueue[index]);
            diagnostics.render_barrier_source_owner_generation[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceOwnerGeneration[index]);
            diagnostics.render_barrier_source_pipe[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderBarrierSourcePipe[index]);
            diagnostics.render_barrier_source_slot[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderBarrierSourceSlot[index]);
            diagnostics.render_barrier_source_target_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceTargetStamp[index]);
            diagnostics.render_barrier_source_stamp_status[index] =
                (int32_t)AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceStampStatus[index]);
            diagnostics.render_barrier_source_driver_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceDriverStamp[index]);
            diagnostics.render_barrier_source_firmware_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceFirmwareStamp[index]);
            diagnostics.render_barrier_destination_pipe[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierDestinationPipe[index]);
            diagnostics.render_barrier_destination_slot[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierDestinationSlot[index]);
            diagnostics.render_barrier_destination_start_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierDestinationStartStamp[index]);
            diagnostics.render_barrier_destination_target_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierDestinationTargetStamp[index]);
            diagnostics.render_barrier_destination_barrier_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierDestinationBarrierStamp[index]);
        }
        AGXW_COPY_RENDER_U32(
            render_init_prediction_valid,
            SubmitRenderInitPredictionValid);
        AGXW_COPY_RENDER_U32(
            render_init_predicted, SubmitRenderInitPredicted);
        AGXW_COPY_RENDER_U32(
            render_init_actual_mask_low, SubmitRenderInitActualMaskLow);
        AGXW_COPY_RENDER_U32(
            render_init_actual_mask_high, SubmitRenderInitActualMaskHigh);
        AGXW_COPY_RENDER_U32(
            render_init_emitted, SubmitRenderInitEmitted);
        for (uint32_t index = 0u;
             index < NTASI_AGX_QUEUE_PIPE_COUNT; index++) {
            diagnostics.render_reserved_ring_count[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderReservedRingCount[index]);
            diagnostics.render_materialized_ring_count[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderMaterializedRingCount[index]);
        }
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT; index++) {
            diagnostics.render_vertex_ring_role[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVertexRingRole[index]);
            diagnostics.render_vertex_ring_dva_low[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVertexRingDvaLow[index]);
            diagnostics.render_vertex_ring_dva_high[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVertexRingDvaHigh[index]);
        }
        AGXW_COPY_RENDER_U32(
            render_scheduler_fence_low, SubmitRenderSchedulerFenceLow);
        AGXW_COPY_RENDER_U32(
            render_scheduler_fence_high, SubmitRenderSchedulerFenceHigh);
#undef AGXW_COPY_RENDER_U32
        diagnostics.tdr_recovery_attempts = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryAttempts);
        diagnostics.tdr_recovery_stage = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryStage);
        diagnostics.tdr_recovery_status = (int32_t)AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryLastStatus);
        diagnostics.tdr_recovery_halt_count_entry_low = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryHaltCountEntryLow);
        diagnostics.tdr_recovery_halt_count_entry_high = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryHaltCountEntryHigh);
        diagnostics.tdr_recovery_halt_count_exit_low = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryHaltCountExitLow);
        diagnostics.tdr_recovery_halt_count_exit_high = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryHaltCountExitHigh);
        diagnostics.tdr_recovery_halted_at_entry = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryHaltedAtEntry);
        diagnostics.tdr_recovery_poll_count = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryPollCount);
        diagnostics.tdr_recovery_boundary_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrInPlaceRecoveryBoundaryStatus);
        diagnostics.tdr_recovery_abandon_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrInPlaceRecoveryAbandonStatus);
        diagnostics.tdr_recovery_event_discard_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrInPlaceRecoveryEventDiscardStatus);
        diagnostics.tdr_recovery_queue_prepare_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrInPlaceRecoveryQueuePrepareStatus);
        diagnostics.tdr_recovery_ready = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryReadyObserved);
        diagnostics.tdr_recovery_successes = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoverySuccesses);
        diagnostics.tdr_recovery_fallback_attempts = AgxwDiagRead32(
            &Adapter->TdrRecoveryFallbackAttempts);
        diagnostics.tdr_recovery_fallback_successes = AgxwDiagRead32(
            &Adapter->TdrRecoveryFallbackSuccesses);
        diagnostics.tdr_recovery_fallback_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrRecoveryFallbackStatus);
        diagnostics.tdr_recovery_restart_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrRecoveryRestartStatus);
        diagnostics.barrier_elision_attempt_count = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionAttemptCount);
        diagnostics.barrier_elision_count = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionCount);
        diagnostics.barrier_elision_original_mask = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionOriginalMask);
        diagnostics.barrier_elision_post_mask = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionPostMask);
        diagnostics.barrier_elision_last_reason = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionLastReason);
        diagnostics.barrier_elision_last_command_index = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionLastCommandIndex);
        diagnostics.barrier_elision_last_kind = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionLastKind);
        diagnostics.barrier_elision_source_queue = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceQueue);
        diagnostics.barrier_elision_source_generation = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceGeneration);
        diagnostics.barrier_elision_source_pipe = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourcePipe);
        diagnostics.barrier_elision_source_slot = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceSlot);
        diagnostics.barrier_elision_source_target_stamp = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceTargetStamp);
        diagnostics.barrier_elision_source_driver_stamp = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceDriverStamp);
        diagnostics.barrier_elision_source_firmware_stamp = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceFirmwareStamp);
        diagnostics.barrier_elision_source_token_low = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceTokenLow);
        diagnostics.barrier_elision_source_token_high = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceTokenHigh);
        diagnostics.barrier_elision_source_scheduler_fence = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceSchedulerFence);
        diagnostics.render_tdr_generation = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrGeneration);
        diagnostics.render_tdr_fragment_micro_dva_low = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrFragmentMicroDvaLow);
        diagnostics.render_tdr_fragment_micro_dva_high = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrFragmentMicroDvaHigh);
        diagnostics.render_tdr_progress_status = (int32_t)AgxwDiagRead32(
            &Adapter->SubmitRenderTdrProgressStatus);
        diagnostics.render_tdr_fragment_work_copy_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderTdrFragmentWorkCopyStatus);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS; index++) {
            diagnostics.render_tdr_fragment_work_tail[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderTdrFragmentWorkTail[index]);
        }
        diagnostics.render_tdr_fragment_attachment_copy_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderTdrFragmentAttachmentCopyStatus);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS; index++) {
            diagnostics.render_tdr_fragment_attachment_word[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderTdrFragmentAttachmentWord[index]);
        }
        diagnostics.render_tdr_fragment_count_copy_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderTdrFragmentCountCopyStatus);
        diagnostics.render_tdr_fragment_count = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrFragmentCount);
        diagnostics.render_tdr_fragment_finalize_copy_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderTdrFragmentFinalizeCopyStatus);
        diagnostics.render_tdr_fragment_finalize_has_attachments =
            AgxwDiagRead32(
                &Adapter->SubmitRenderTdrFragmentFinalizeHasAttachments);
        diagnostics.render_tdr_fragment_work_dva_low = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrFragmentWorkDvaLow);
        diagnostics.render_tdr_fragment_work_dva_high = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrFragmentWorkDvaHigh);
        diagnostics.render_tdr_retained_backing_count = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrRetainedBackingCount);
        diagnostics.pnp_stop_attempts = AgxwDiagRead32(
            &Adapter->PnpStopAttempts);
        diagnostics.pnp_stop_successes = AgxwDiagRead32(
            &Adapter->PnpStopSuccesses);
        diagnostics.pnp_restart_attempts = AgxwDiagRead32(
            &Adapter->PnpRestartAttempts);
        diagnostics.pnp_restart_successes = AgxwDiagRead32(
            &Adapter->PnpRestartSuccesses);
        diagnostics.pnp_restart_status = (int32_t)AgxwDiagRead32(
            &Adapter->PnpRestartStatus);
        diagnostics.lifecycle_restart_stage = AgxwDiagRead32(
            &Adapter->LifecycleRestartStage);
        diagnostics.lifecycle_restart_status = (int32_t)AgxwDiagRead32(
            &Adapter->LifecycleRestartStatus);
        diagnostics.lifecycle_owner_mask = AgxwDiagRead32(
            &Adapter->LifecycleOwnerMask);
        diagnostics.lifecycle_owner_polls = AgxwDiagRead32(
            &Adapter->LifecycleOwnerPolls);
        diagnostics.hardware_completion_poll_work_requests =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkRequestCount);
        diagnostics.hardware_completion_poll_work_enqueued =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkEnqueueCount);
        diagnostics.hardware_completion_poll_work_coalesced =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkCoalescedCount);
        diagnostics.hardware_completion_poll_work_queued =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkQueued);
        diagnostics.hardware_completion_poll_work_followup =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkFollowup);
        diagnostics.hardware_completion_poll_work_active =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkActive);
        diagnostics.hardware_completion_poll_work_active_peak =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkActivePeak);
        diagnostics.hardware_completion_poll_work_entries =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkEntryCount);
        diagnostics.hardware_completion_poll_work_exits =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkExitCount);
        diagnostics.hardware_completion_poll_work_last_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkLastStatus);
        diagnostics.application_completion_drain_entries =
            AgxwDiagRead32(
                &Adapter->ApplicationCompletionDrainEntryCount);
        diagnostics.application_completion_drain_owner_busy =
            AgxwDiagRead32(
                &Adapter->ApplicationCompletionDrainOwnerBusyCount);
        diagnostics.application_completion_drain_owned =
            AgxwDiagRead32(
                &Adapter->ApplicationCompletionDrainOwnedCount);
        diagnostics.application_completion_drain_exits =
            AgxwDiagRead32(
                &Adapter->ApplicationCompletionDrainExitCount);
        diagnostics.scheduler_dpc_request_generation =
            AgxwDiagRead32(&Adapter->SchedulerDpcRequestGeneration);
        diagnostics.scheduler_dpc_ack_generation =
            AgxwDiagRead32(&Adapter->SchedulerDpcAckGeneration);
        diagnostics.scheduler_dpc_active =
            AgxwDiagRead32(&Adapter->SchedulerDpcActive);
        diagnostics.scheduler_dpc_requests =
            AgxwDiagRead32(&Adapter->SchedulerDpcRequestCount);
        diagnostics.scheduler_dpc_queue_attempts =
            AgxwDiagRead32(&Adapter->SchedulerDpcQueueAttemptCount);
        diagnostics.scheduler_dpc_queue_successes =
            AgxwDiagRead32(&Adapter->SchedulerDpcQueueSuccessCount);
        diagnostics.scheduler_dpc_queue_false =
            AgxwDiagRead32(&Adapter->SchedulerDpcQueueFalseCount);
        diagnostics.scheduler_dpc_coalesced =
            AgxwDiagRead32(&Adapter->SchedulerDpcCoalescedCount);
        diagnostics.scheduler_dpc_entries =
            AgxwDiagRead32(&Adapter->SchedulerDpcEntryCount);
        diagnostics.scheduler_dpc_exits =
            AgxwDiagRead32(&Adapter->SchedulerDpcExitCount);
        diagnostics.scheduler_dpc_notifies =
            AgxwDiagRead32(&Adapter->SchedulerDpcNotifyCount);
        diagnostics.scheduler_dpc_reruns =
            AgxwDiagRead32(&Adapter->SchedulerDpcRerunCount);
        diagnostics.scheduler_dpc_retry_attempts =
            AgxwDiagRead32(&Adapter->SchedulerDpcRetryAttemptCount);
        diagnostics.scheduler_dpc_retry_queued =
            AgxwDiagRead32(&Adapter->SchedulerDpcRetryQueuedCount);
        diagnostics.scheduler_dpc_retry_coalesced =
            AgxwDiagRead32(&Adapter->SchedulerDpcRetryCoalescedCount);
        diagnostics.scheduler_dpc_retry_fires =
            AgxwDiagRead32(&Adapter->SchedulerDpcRetryFireCount);
        diagnostics.cdd_present_entries =
            AgxwDiagRead32(&Adapter->CddPresentEntryCount);
        diagnostics.cdd_present_blts =
            AgxwDiagRead32(&Adapter->CddPresentBltCount);
        diagnostics.cdd_present_color_fills =
            AgxwDiagRead32(&Adapter->CddPresentColorFillCount);
        diagnostics.cdd_present_packets_accepted =
            AgxwDiagRead32(&Adapter->CddPresentPacketAcceptedCount);
        diagnostics.cdd_present_packets_executed =
            AgxwDiagRead32(&Adapter->CddPresentPacketExecutedCount);
        diagnostics.cdd_present_failures =
            AgxwDiagRead32(&Adapter->CddPresentFailureCount);
        diagnostics.cdd_present_last_status =
            (int32_t)AgxwDiagRead32(&Adapter->CddPresentLastStatus);
        diagnostics.cdd_present_diagnostic_refreshes =
            AgxwDiagRead32(&Adapter->CddPresentDiagnosticRefreshCount);
        diagnostics.cdd_present_diagnostic_refresh_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentDiagnosticRefreshStatus);
        diagnostics.cdd_present_last_reject_reason =
            AgxwDiagRead32(&Adapter->CddPresentLastRejectReason);
        diagnostics.cdd_present_last_flags =
            AgxwDiagRead32(&Adapter->CddPresentLastFlags);
        diagnostics.cdd_present_last_context_flags =
            AgxwDiagRead32(&Adapter->CddPresentLastContextFlags);
        diagnostics.cdd_present_last_source_shape =
            AgxwDiagRead32(&Adapter->CddPresentLastSourceShape);
        diagnostics.cdd_present_last_destination_shape =
            AgxwDiagRead32(&Adapter->CddPresentLastDestinationShape);
        diagnostics.cdd_present_last_num_src_allocations =
            AgxwDiagRead32(&Adapter->CddPresentLastNumSrcAllocations);
        diagnostics.cdd_present_last_num_dst_allocations =
            AgxwDiagRead32(&Adapter->CddPresentLastNumDstAllocations);
        diagnostics.cdd_present_last_subrect_count =
            AgxwDiagRead32(&Adapter->CddPresentLastSubRectCount);
        diagnostics.cdd_present_last_multipass_offset =
            AgxwDiagRead32(&Adapter->CddPresentLastMultipassOffset);
        diagnostics.cdd_present_execute_stage =
            AgxwDiagRead32(&Adapter->CddPresentExecuteStage);
        diagnostics.cdd_present_execute_raw_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteRawStatus);
        diagnostics.cdd_present_execute_source_state =
            AgxwDiagRead32(&Adapter->CddPresentExecuteSourceState);
        diagnostics.cdd_present_execute_destination_state =
            AgxwDiagRead32(&Adapter->CddPresentExecuteDestinationState);
        diagnostics.cdd_present_execute_source_format =
            AgxwDiagRead32(&Adapter->CddPresentExecuteSourceFormat);
        diagnostics.cdd_present_execute_destination_format =
            AgxwDiagRead32(&Adapter->CddPresentExecuteDestinationFormat);
        diagnostics.cdd_present_execute_source_width =
            AgxwDiagRead32(&Adapter->CddPresentExecuteSourceWidth);
        diagnostics.cdd_present_execute_source_height =
            AgxwDiagRead32(&Adapter->CddPresentExecuteSourceHeight);
        diagnostics.cdd_present_execute_destination_width =
            AgxwDiagRead32(&Adapter->CddPresentExecuteDestinationWidth);
        diagnostics.cdd_present_execute_destination_height =
            AgxwDiagRead32(&Adapter->CddPresentExecuteDestinationHeight);
        diagnostics.cdd_present_execute_source_rect_width =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteSourceRectWidth);
        diagnostics.cdd_present_execute_source_rect_height =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteSourceRectHeight);
        diagnostics.cdd_present_execute_destination_rect_width =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteDestinationRectWidth);
        diagnostics.cdd_present_execute_destination_rect_height =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteDestinationRectHeight);
        diagnostics.cdd_present_execute_source_resolve_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteSourceResolveStatus);
        diagnostics.cdd_present_execute_destination_resolve_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteDestinationResolveStatus);
        {
            uint64_t generation =
                (uint64_t)InterlockedCompareExchange64(
                    &Adapter->DisplayFlipGeneration, 0, 0);
            uint64_t dequeuedGeneration =
                (uint64_t)InterlockedCompareExchange64(
                    &Adapter->DisplayFlipDequeuedGeneration, 0, 0);
            uint64_t completedGeneration =
                (uint64_t)InterlockedCompareExchange64(
                    &Adapter->DisplayFlipCompletedGeneration, 0, 0);

            diagnostics.display_flip_generation_low = (uint32_t)generation;
            diagnostics.display_flip_generation_high =
                (uint32_t)(generation >> 32);
            diagnostics.display_flip_dequeued_generation_low =
                (uint32_t)dequeuedGeneration;
            diagnostics.display_flip_dequeued_generation_high =
                (uint32_t)(dequeuedGeneration >> 32);
            diagnostics.display_flip_completed_generation_low =
                (uint32_t)completedGeneration;
            diagnostics.display_flip_completed_generation_high =
                (uint32_t)(completedGeneration >> 32);
        }
        diagnostics.display_flip_last_status =
            (int32_t)AgxwDiagRead32(&Adapter->DisplayFlipLastStatus);
        diagnostics.display_get_or_map_attempts =
            AgxwDiagRead32(&Adapter->DisplayGetOrMapAttemptCount);
        diagnostics.display_get_or_map_last_status =
            (int32_t)AgxwDiagRead32(&Adapter->DisplayGetOrMapLastStatus);
        diagnostics.display_get_or_map_last_stage =
            AgxwDiagRead32(&Adapter->DisplayGetOrMapLastStage);
        diagnostics.display_map_scanout_attempts =
            AgxwDiagRead32(&Adapter->DisplayMapScanoutAttemptCount);
        diagnostics.display_map_scanout_last_status =
            (int32_t)AgxwDiagRead32(&Adapter->DisplayMapScanoutLastStatus);
        diagnostics.display_map_scanout_last_stage =
            AgxwDiagRead32(&Adapter->DisplayMapScanoutLastStage);
        diagnostics.display_compatibility_copy_attempts =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyAttemptCount);
        diagnostics.display_compatibility_copy_successes =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopySuccessCount);
        diagnostics.display_compatibility_copy_last_stage =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastStage);
        diagnostics.display_compatibility_copy_last_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastStatus);
        diagnostics.display_compatibility_copy_last_page_index =
            (int32_t)AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastPageIndex);
        diagnostics.display_compatibility_copy_last_page_state =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastPageState);
        diagnostics.display_compatibility_copy_last_source =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastSource);
        diagnostics.display_compatibility_copy_last_length =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastLength);
        diagnostics.set_root_calls =
            AgxwDiagRead32(&Adapter->SetRootCalls);
        diagnostics.set_root_successes =
            AgxwDiagRead32(&Adapter->SetRootSuccesses);
        diagnostics.set_root_failures =
            AgxwDiagRead32(&Adapter->SetRootFailures);
        diagnostics.set_root_last_stage =
            AgxwDiagRead32(&Adapter->SetRootLastStage);
        diagnostics.set_root_last_detail =
            AgxwDiagRead32(&Adapter->SetRootLastDetail);
        diagnostics.set_root_context_low =
            AgxwDiagRead32(&Adapter->SetRootContextLow);
        diagnostics.set_root_context_high =
            AgxwDiagRead32(&Adapter->SetRootContextHigh);
        diagnostics.set_root_segment_id =
            AgxwDiagRead32(&Adapter->SetRootSegmentId);
        diagnostics.set_root_offset_low =
            AgxwDiagRead32(&Adapter->SetRootOffsetLow);
        diagnostics.set_root_offset_high =
            AgxwDiagRead32(&Adapter->SetRootOffsetHigh);
        diagnostics.set_root_num_entries =
            AgxwDiagRead32(&Adapter->SetRootNumEntries);
        diagnostics.set_root_vm_id =
            AgxwDiagRead32(&Adapter->SetRootVmId);
        diagnostics.set_root_process_low =
            AgxwDiagRead32(&Adapter->SetRootProcessLow);
        diagnostics.set_root_process_high =
            AgxwDiagRead32(&Adapter->SetRootProcessHigh);
        diagnostics.set_root_desired_low =
            AgxwDiagRead32(&Adapter->SetRootDesiredLow);
        diagnostics.set_root_desired_high =
            AgxwDiagRead32(&Adapter->SetRootDesiredHigh);
        diagnostics.set_root_current_low =
            AgxwDiagRead32(&Adapter->SetRootCurrentLow);
        diagnostics.set_root_current_high =
            AgxwDiagRead32(&Adapter->SetRootCurrentHigh);
        diagnostics.set_root_resolved_low =
            AgxwDiagRead32(&Adapter->SetRootResolvedLow);
        diagnostics.set_root_resolved_high =
            AgxwDiagRead32(&Adapter->SetRootResolvedHigh);
        diagnostics.set_root_historical_match =
            AgxwDiagRead32(&Adapter->SetRootHistoricalMatch);
        diagnostics.set_root_backend_result =
            (int32_t)AgxwDiagRead32(&Adapter->SetRootBackendResult);
        diagnostics.set_root_platform_status =
            (int32_t)AgxwDiagRead32(&Adapter->SetRootPlatformStatus);
        diagnostics.set_root_mapper_status =
            (int32_t)AgxwDiagRead32(&Adapter->SetRootMapperStatus);
        diagnostics.set_root_context_kind =
            AgxwDiagRead32(&Adapter->SetRootContextKind);
        diagnostics.set_root_device_low =
            AgxwDiagRead32(&Adapter->SetRootDeviceLow);
        diagnostics.set_root_device_high =
            AgxwDiagRead32(&Adapter->SetRootDeviceHigh);
        diagnostics.set_root_device_flags =
            AgxwDiagRead32(&Adapter->SetRootDeviceFlags);
        diagnostics.cdd_source_resolve_allocation_pages =
            AgxwDiagRead32(&Adapter->CddSourceResolveAllocationPages);
        diagnostics.cdd_source_resolve_mapping_matches =
            AgxwDiagRead32(&Adapter->CddSourceResolveMappingMatches);
        diagnostics.cdd_source_resolve_mapped_pages =
            AgxwDiagRead32(&Adapter->CddSourceResolveMappedPages);
        diagnostics.cdd_source_resolve_base_found =
            AgxwDiagRead32(&Adapter->CddSourceResolveBaseFound);
        diagnostics.cdd_source_resolve_base_offset_pages =
            AgxwDiagRead32(&Adapter->CddSourceResolveBaseOffsetPages);
        diagnostics.cdd_source_resolve_base_page_count =
            AgxwDiagRead32(&Adapter->CddSourceResolveBasePageCount);
        diagnostics.cdd_source_resolve_contiguous_pages =
            AgxwDiagRead32(&Adapter->CddSourceResolveContiguousPages);
        diagnostics.cdd_source_resolve_reject_partial =
            AgxwDiagRead32(&Adapter->CddSourceResolveRejectPartial);
        diagnostics.cdd_source_resolve_reject_align =
            AgxwDiagRead32(&Adapter->CddSourceResolveRejectAlign);
        diagnostics.cdd_source_resolve_reject_discontiguous =
            AgxwDiagRead32(&Adapter->CddSourceResolveRejectDiscontiguous);
        diagnostics.cdd_fallback_fail_page_index =
            (int32_t)AgxwDiagRead32(&Adapter->CddFallbackFailPageIndex);
        diagnostics.cdd_fallback_fail_predicate =
            AgxwDiagRead32(&Adapter->CddFallbackFailPredicate);
        diagnostics.cdd_fallback_fail_like_count =
            AgxwDiagRead32(&Adapter->CddFallbackFailLikeCount);
        diagnostics.cdd_fallback_fail_last_page =
            AgxwDiagRead32(&Adapter->CddFallbackFailLastPage);
        diagnostics.cdd_fallback_scanned_pages =
            AgxwDiagRead32(&Adapter->CddFallbackScannedPages);
        diagnostics.cdd_fallback_fail_record_state =
            AgxwDiagRead32(&Adapter->CddFallbackFailRecordState);
        diagnostics.cdd_patch_call_count =
            AgxwDiagRead32(&Adapter->CddPatchCallCount);
        diagnostics.cdd_patch_paging_count =
            AgxwDiagRead32(&Adapter->CddPatchPagingCount);
        diagnostics.cdd_patch_record_null_count =
            AgxwDiagRead32(&Adapter->CddPatchRecordNullCount);
        diagnostics.cdd_patch_reject_count =
            AgxwDiagRead32(&Adapter->CddPatchRejectCount);
        diagnostics.cdd_patch_promoted_count =
            AgxwDiagRead32(&Adapter->CddPatchPromotedCount);
        diagnostics.cdd_patch_last_patch_list_length =
            AgxwDiagRead32(&Adapter->CddPatchLastPatchListLength);
        diagnostics.flip_present_entry =
            AgxwDiagRead32(&Adapter->FlipPresentEntryCount);
        diagnostics.flip_present_ready =
            AgxwDiagRead32(&Adapter->FlipPresentReadyCount);
        diagnostics.flip_present_reject =
            AgxwDiagRead32(&Adapter->FlipPresentRejectCount);
        diagnostics.flip_present_reject_reason =
            AgxwDiagRead32(&Adapter->FlipPresentLastRejectReason);
        for (ULONG isr_i = 0; isr_i < 8u; ++isr_i)
            diagnostics.isr_message_counts[isr_i] =
                AgxwDiagRead32(&Adapter->IsrMessageCounts[isr_i]);
        diagnostics.isr_last_message =
            AgxwDiagRead32(&Adapter->IsrLastMessage);
        diagnostics.isr_unclaimed_entries =
            AgxwDiagRead32(&Adapter->IsrUnclaimedEntries);
        diagnostics.isr_last_gate_mask =
            AgxwDiagRead32(&Adapter->IsrLastGateMask);
        diagnostics.isr_gated_entries =
            AgxwDiagRead32(&Adapter->IsrGatedEntries);
        diagnostics.completion_poison_site =
            AgxwDiagRead32(&Adapter->CompletionPoisonSite);
        diagnostics.completion_poison_status =
            AgxwDiagRead32(&Adapter->CompletionPoisonStatus);
        diagnostics.cdd_source_va_low =
            AgxwDiagRead32(&Adapter->CddSourceVaLow);
        diagnostics.cdd_source_va_high =
            AgxwDiagRead32(&Adapter->CddSourceVaHigh);
        diagnostics.cdd_destination_va_low =
            AgxwDiagRead32(&Adapter->CddDestinationVaLow);
        diagnostics.cdd_destination_va_high =
            AgxwDiagRead32(&Adapter->CddDestinationVaHigh);
        diagnostics.cdd_va_copy_attempts =
            AgxwDiagRead32(&Adapter->CddVaCopyAttempts);
        diagnostics.cdd_va_copy_successes =
            AgxwDiagRead32(&Adapter->CddVaCopySuccesses);
        diagnostics.cdd_va_copy_last_status =
            (int32_t)AgxwDiagRead32(&Adapter->CddVaCopyLastStatus);
        diagnostics.cdd_va_copy_failure_va_low =
            AgxwDiagRead32(&Adapter->CddVaCopyFailureVaLow);
        diagnostics.cdd_va_copy_failure_va_high =
            AgxwDiagRead32(&Adapter->CddVaCopyFailureVaHigh);
        diagnostics.cdd_va_copy_byte_or =
            AgxwDiagRead32(&Adapter->CddVaCopyByteOr);
        diagnostics.cdd_va_copy_nonzero_pages =
            AgxwDiagRead32(&Adapter->CddVaCopyNonZeroPages);
        diagnostics.cdd_va_copy_pages_copied =
            AgxwDiagRead32(&Adapter->CddVaCopyPagesCopied);
        diagnostics.cdd_va_copy_first_nonzero_offset =
            AgxwDiagRead32(&Adapter->CddVaCopyFirstNonZeroOffset);
        diagnostics.cdd_source_pitch =
            AgxwDiagRead32(&Adapter->CddSourcePitch);
        diagnostics.cdd_destination_pitch =
            AgxwDiagRead32(&Adapter->CddDestinationPitch);
        diagnostics.isr_entries = AgxwDiagRead32(&Adapter->IsrEntries);
        diagnostics.isr_claims = AgxwDiagRead32(&Adapter->IsrClaims);
        diagnostics.isr_display_claims =
            AgxwDiagRead32(&Adapter->IsrDisplayClaims);
        diagnostics.isr_mailbox_messages =
            AgxwDiagRead32(&Adapter->IsrMailboxMessages);
        /* v118: display lifecycle only. Callback and worker producers are
         * gated scalars. SetAddress piggybacks its existing unconditional
         * trace. This query performs bounded queue/ring snapshots off the hot
         * path. */
        diagnostics.display_callback_entry_count =
            AgxwDiagRead32(&Adapter->DisplayCallbackEntryCount);
        diagnostics.display_callback_entry_pending_count =
            AgxwDiagRead32(&Adapter->DisplayCallbackEntryPendingCount);
        diagnostics.display_callback_entry_no_pending_count =
            AgxwDiagRead32(&Adapter->DisplayCallbackEntryNoPendingCount);
        diagnostics.display_callback_drop_count =
            AgxwDiagRead32(&Adapter->DisplayCallbackDropCount);
        diagnostics.display_callback_enqueue_sequence =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayCompletionEnqueueSequence, 0, 0);
        diagnostics.display_callback_dequeue_sequence =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayCompletionDequeueSequence, 0, 0);
        diagnostics.display_completion_match_count =
            AgxwDiagRead32(&Adapter->DisplayCompletionMatchCount);
        diagnostics.display_completion_no_pending_count =
            AgxwDiagRead32(&Adapter->DisplayCompletionNoPendingCount);
        diagnostics.display_completion_token_mismatch_count =
            AgxwDiagRead32(&Adapter->DisplayCompletionTokenMismatchCount);
        diagnostics.display_completion_mismatch_count =
            diagnostics.display_completion_no_pending_count +
            diagnostics.display_completion_token_mismatch_count;
        diagnostics.display_completion_uncorrelated_count =
            AgxwDiagRead32(&Adapter->DisplayUncorrelatedCompletions);
        diagnostics.display_completion_overflow =
            AgxwDiagRead32(&Adapter->DisplayCompletionOverflow);
        diagnostics.display_completion_first_mismatch_reason =
            AgxwDiagRead32(
                &Adapter->DisplayCompletionFirstMismatchReason);
        diagnostics.display_completion_first_expected_token =
            AgxwDiagRead32(
                &Adapter->DisplayCompletionFirstExpectedToken);
        diagnostics.display_completion_first_received_token =
            AgxwDiagRead32(
                &Adapter->DisplayCompletionFirstReceivedToken);
        diagnostics.display_completion_first_pending_flip_generation =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayCompletionFirstPendingFlipGeneration, 0, 0);
        diagnostics.display_completion_first_received_completion_generation =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayCompletionFirstReceivedCompletionGeneration,
                0, 0);
        {
            LONG pending = InterlockedCompareExchange(
                &Adapter->DisplayPendingPresent.InUse, 0, 0);

            diagnostics.display_pending_present_in_use =
                pending != 0 ? 1u : 0u;
            if (pending != 0) {
                LONG64 generation = InterlockedCompareExchange64(
                    &Adapter->DisplayPendingDiagGeneration, 0, 0);
                LONG64 start = InterlockedCompareExchange64(
                    &Adapter->DisplayPendingDiagStartQpc, 0, 0);
                LONG64 now = KeQueryPerformanceCounter(NULL).QuadPart;

                diagnostics.display_pending_present_token =
                    AgxwDiagRead32(&Adapter->DisplayPendingDiagToken);
                diagnostics.display_pending_present_generation =
                    (uint64_t)generation;
                if (start > 0 && now > start) {
                    diagnostics.display_pending_present_age_ticks =
                        (uint64_t)(now - start);
                }
            }
        }
        {
            ULONG index;

            for (index = 0u;
                 index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
                PAGXW_DISPLAY_FLIP_SLOT slot =
                    &Adapter->DisplayFlipSlots[index];
                LONG busy = InterlockedCompareExchange(&slot->Busy, 0, 0);
                LONG ready = InterlockedCompareExchange(&slot->Ready, 0, 0);

                if (busy != 0) {
                    diagnostics.display_flip_slot_busy_bitmap |=
                        UINT32_C(1) << index;
                    diagnostics.display_flip_slot_generation[index] =
                        (uint64_t)InterlockedCompareExchange64(
                            (volatile LONG64 *)&slot->Generation, 0, 0);
                    if (ready == AGXW_DISPLAY_FLIP_READY) {
                        diagnostics.display_flip_slot_ready_bitmap |=
                            UINT32_C(1) << index;
                    } else if (ready ==
                               AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED) {
                        diagnostics.display_flip_slot_deferred_bitmap |=
                            UINT32_C(1) << index;
                    }
                }
            }
        }
        diagnostics.display_worker_last_break_reason =
            AgxwDiagRead32(&Adapter->DisplayWorkerLastBreakReason);
        {
            ULONG index;

            for (index = 0u;
                 index < AGXW_DISPLAY_WORKER_BREAK_REASON_COUNT; index++) {
                diagnostics.display_worker_break_count[index] =
                    AgxwDiagRead32(
                        &Adapter->DisplayWorkerBreakCount[index]);
            }
        }
        diagnostics.display_set_address_calls =
            AgxwDiagRead32(&Adapter->SetAddressTrace.SetAddressCalls);
        diagnostics.display_set_address_last_context_count =
            (int32_t)AgxwDiagRead32(
                &Adapter->SetAddressTrace.SetAddressContextCount);
        diagnostics.display_set_address_last_flags =
            AgxwDiagRead32(&Adapter->SetAddressTrace.SetAddressFlags);
        diagnostics.display_set_address_accepted_count =
            AgxwDiagRead32(&Adapter->DisplaySetAddressAcceptedCount);
        diagnostics.display_set_address_rejected_count =
            AgxwDiagRead32(&Adapter->DisplaySetAddressRejectedCount);
        diagnostics.display_set_address_last_reject_reason =
            AgxwDiagRead32(
                &Adapter->SetAddressTrace.SetAddressRejectReason);
        diagnostics.display_set_address_last_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SetAddressTrace.SetAddressStatus);
        diagnostics.display_set_address_last_accepted_generation =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplaySetAddressAcceptedGeneration, 0, 0);
        diagnostics.vidpn_visibility_transition_count =
            AgxwDiagRead32(&Adapter->VidPnVisibilityTransitionCount);
        diagnostics.vidpn_visibility_duplicate_count =
            AgxwDiagRead32(&Adapter->VidPnVisibilityDuplicateCount);
        diagnostics.vidpn_visibility_event_count =
            AgxwDiagRead32(&Adapter->VidPnVisibilityEventCount);
        {
            ULONG index;

            for (index = 0u;
                 index < AGXW_VISIBILITY_EVENT_RING_COUNT; index++) {
                struct agxw_visibility_event *source =
                    &Adapter->VidPnVisibilityEvents[index];
                struct agxw_visibility_event *destination =
                    &diagnostics.vidpn_visibility_events[index];
                LONG serialBefore = InterlockedCompareExchange(
                    (volatile LONG *)&source->serial, 0, 0);
                LONG serialAfter;

                if (serialBefore <= 0)
                    continue;
                KeMemoryBarrier();
                RtlCopyMemory(destination, source, sizeof(*destination));
                KeMemoryBarrier();
                serialAfter = InterlockedCompareExchange(
                    (volatile LONG *)&source->serial, 0, 0);
                if (serialAfter != serialBefore ||
                    destination->serial != (uint32_t)serialBefore) {
                    RtlZeroMemory(destination, sizeof(*destination));
                }
            }
        }
        _Static_assert(
            sizeof(struct apple_display_direct_v3_diagnostics_v1) ==
                AGXW_DISPLAY_DIRECT_V3_DIAGNOSTICS_BYTES,
            "AppleDisplay DV3D snapshot size drift");
        _Static_assert(
            FIELD_OFFSET(
                struct agxw_paging_diagnostics,
                display_direct_v3_diagnostics) %
                    __alignof(
                        struct apple_display_direct_v3_diagnostics_v1) ==
                0u,
            "AppleDisplay DV3D snapshot alignment drift");
        {
            struct apple_display_direct_v3_diagnostics_v1 displayDiagnostics;

            AppleDisplayDirectV3Snapshot(&displayDiagnostics);
            RtlCopyMemory(
                diagnostics.display_direct_v3_diagnostics,
                &displayDiagnostics, sizeof(displayDiagnostics));
        }
        diagnostics.mailbox_application_ring_high_water =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MailboxApplicationRingHighWater, 0, 0);
        diagnostics.mailbox_application_drain_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MailboxApplicationDrainCount, 0, 0);
        diagnostics.mailbox_application_drain_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MailboxApplicationDrainSuccessCount, 0, 0);
        diagnostics.mailbox_application_drain_retry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MailboxApplicationDrainRetryCount, 0, 0);
        diagnostics.mailbox_application_drain_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MailboxApplicationDrainFailureCount, 0, 0);
        diagnostics.mailbox_worker_rerun_request_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MailboxWorkerRerunRequestCount, 0, 0);
        diagnostics.mailbox_worker_retry_park_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MailboxWorkerRetryParkCount, 0, 0);
        diagnostics.mailbox_worker_retry_arm_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->MailboxWorkerRetryArmFailureCount, 0, 0);
#define AGXW_COPY_READSET_REUSE(Field, Member)                          \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(     \
            &Adapter->Member, 0, 0)
        AGXW_COPY_READSET_REUSE(
            submit_read_set_reuse_samples, SubmitReadSetReuseSamples);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_reuse_primed, SubmitReadSetReusePrimed);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_logical_matches, SubmitReadSetLogicalMatches);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_logical_changes, SubmitReadSetLogicalChanges);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_backing_matches, SubmitReadSetBackingMatches);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_backing_changes, SubmitReadSetBackingChanges);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_repeated_ranges, SubmitReadSetRepeatedRanges);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_repeated_pages, SubmitReadSetRepeatedPages);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_repeated_direct_pages,
            SubmitReadSetRepeatedDirectPages);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_repeated_shadow_pages,
            SubmitReadSetRepeatedShadowPages);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_repeated_bytes, SubmitReadSetRepeatedBytes);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_stable_backing_pages,
            SubmitReadSetStableBackingPages);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_stable_backing_direct_pages,
            SubmitReadSetStableBackingDirectPages);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_stable_backing_shadow_pages,
            SubmitReadSetStableBackingShadowPages);
        AGXW_COPY_READSET_REUSE(
            submit_read_set_max_logical_streak,
            SubmitReadSetMaxLogicalStreak);
#undef AGXW_COPY_READSET_REUSE
        diagnostics.preempt_completion_tail_attempts =
            AgxwDiagRead32(&Adapter->PreemptCompletionTailAttempts);
        diagnostics.preempt_completion_tail_publish_events =
            AgxwDiagRead32(
                &Adapter->PreemptCompletionTailPublishEvents);
        diagnostics.preempt_completion_tail_published_count =
            AgxwDiagRead32(
                &Adapter->PreemptCompletionTailPublishedCount);
        diagnostics.preempt_completion_tail_pending_after_publish =
            AgxwDiagRead32(
                &Adapter->PreemptCompletionTailPendingAfterPublish);
        diagnostics.preempt_completion_tail_dpc_requests =
            AgxwDiagRead32(
                &Adapter->PreemptCompletionTailDpcRequests);
        diagnostics.preempt_completion_tail_publish_before_dpc =
            AgxwDiagRead32(
                &Adapter->PreemptCompletionTailPublishBeforeDpc);
        diagnostics.preempt_completion_tail_order_failures =
            AgxwDiagRead32(
                &Adapter->PreemptCompletionTailOrderFailures);
        diagnostics.preempt_completion_tail_reserved =
            agxw_preempt_diagnostic_state(
                AgxwDiagRead32(&Adapter->PreemptTransactionState),
                (uint64_t)InterlockedCompareExchange64(
                    &Adapter->PreemptAdmissionRundown, 0, 0),
                AgxwDiagRead32(
                    &Adapter->PreemptTransactionBoundaryReady) != 0u);
        diagnostics.scheduler_worker_dispatches =
            AgxwDiagRead32(&Adapter->SchedulerWorkerDispatches);
        diagnostics.scheduler_worker_legacy_published =
            AgxwDiagRead32(&Adapter->SchedulerWorkerLegacyPublished);
        diagnostics.scheduler_worker_legacy_pending =
            AgxwDiagRead32(&Adapter->SchedulerWorkerLegacyPending);
        diagnostics.scheduler_worker_preempt_published =
            AgxwDiagRead32(&Adapter->SchedulerWorkerPreemptPublished);
        diagnostics.scheduler_worker_preempt_pending =
            AgxwDiagRead32(&Adapter->SchedulerWorkerPreemptPending);
        diagnostics.scheduler_worker_dpc_requests =
            AgxwDiagRead32(&Adapter->SchedulerWorkerDpcRequests);
        diagnostics.scheduler_worker_published_before_dpc =
            AgxwDiagRead32(
                &Adapter->SchedulerWorkerPublishedBeforeDpc);
        diagnostics.scheduler_worker_order_failures =
            AgxwDiagRead32(&Adapter->SchedulerWorkerOrderFailures);
        {
            uint32_t phase;

            for (phase = 0u;
                 phase < AGXW_SUBMIT_PERF_PHASE_COUNT; phase++) {
                diagnostics.submit_perf_phase_calls[phase] =
                    (uint64_t)InterlockedCompareExchange64(
                        &Adapter->SubmitPerfPhaseCalls[phase], 0, 0);
                diagnostics.submit_perf_phase_ticks[phase] =
                    (uint64_t)InterlockedCompareExchange64(
                        &Adapter->SubmitPerfPhaseTicks[phase], 0, 0);
            }
        }
#define AGXW_COPY_ATTRIBUTION_U64(Field, Member)                         \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_ATTRIBUTION_U64(
            submit_perf_device_lock_hold_segments,
            SubmitPerfDeviceLockHoldSegments);
        AGXW_COPY_ATTRIBUTION_U64(
            submit_perf_device_lock_hold_ticks,
            SubmitPerfDeviceLockHoldTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            completion_perf_device_lock_wait_calls,
            CompletionPerfDeviceLockWaitCalls);
        AGXW_COPY_ATTRIBUTION_U64(
            completion_perf_device_lock_wait_ticks,
            CompletionPerfDeviceLockWaitTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            completion_perf_device_lock_hold_calls,
            CompletionPerfDeviceLockHoldCalls);
        AGXW_COPY_ATTRIBUTION_U64(
            completion_perf_device_lock_hold_ticks,
            CompletionPerfDeviceLockHoldTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            read_retention_release_calls,
            ReadRetentionReleaseCalls);
        AGXW_COPY_ATTRIBUTION_U64(
            read_retention_release_refs,
            ReadRetentionReleaseRefs);
        AGXW_COPY_ATTRIBUTION_U64(
            read_retention_release_slots,
            ReadRetentionReleaseSlots);
        AGXW_COPY_ATTRIBUTION_U64(
            read_retention_release_ticks,
            ReadRetentionReleaseTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_core_calls,
            MaterializeCoreCalls);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_core_ticks,
            MaterializeCoreTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_capture_calls,
            MaterializeCaptureCalls);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_capture_ticks,
            MaterializeCaptureTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_validate_ticks,
            MaterializeValidateTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_dry_run_ticks,
            MaterializeDryRunTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_global_clear_ticks,
            MaterializeGlobalClearTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_vm_clear_ticks,
            MaterializeVmClearTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_write_run_ticks,
            MaterializeWriteRunTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_global_clear_bytes,
            MaterializeGlobalClearBytes);
        AGXW_COPY_ATTRIBUTION_U64(
            materialize_vm_clear_bytes,
            MaterializeVmClearBytes);
        AGXW_COPY_ATTRIBUTION_U64(
            vm_shared_publish_calls,
            VmSharedPublishCalls);
        AGXW_COPY_ATTRIBUTION_U64(
            vm_shared_publish_bytes,
            VmSharedPublishBytes);
        AGXW_COPY_ATTRIBUTION_U64(
            vm_shared_publish_pages,
            VmSharedPublishPages);
        AGXW_COPY_ATTRIBUTION_U64(
            vm_private_clean_calls,
            VmPrivateCleanCalls);
        AGXW_COPY_ATTRIBUTION_U64(
            vm_private_clean_ticks,
            VmPrivateCleanTicks);
        AGXW_COPY_ATTRIBUTION_U64(
            vm_private_clean_bytes,
            VmPrivateCleanBytes);
        AGXW_COPY_ATTRIBUTION_U64(
            vm_private_clean_pages,
            VmPrivateCleanPages);
        AGXW_COPY_ATTRIBUTION_U64(
            vm_private_clean_runs,
            VmPrivateCleanRuns);
        AGXW_COPY_ATTRIBUTION_U64(
            vm_private_clean_fallback_pages,
            VmPrivateCleanFallbackPages);
#undef AGXW_COPY_ATTRIBUTION_U64
        {
            uint32_t index;

            for (index = 0u;
                 index < AGXW_SUBMIT_BACKING_PERF_STAGE_COUNT; index++) {
                diagnostics.submit_backing_stage_calls[index] =
                    (uint64_t)InterlockedCompareExchange64(
                        &Adapter->SubmitBackingStageCalls[index], 0, 0);
                diagnostics.submit_backing_stage_ticks[index] =
                    (uint64_t)InterlockedCompareExchange64(
                        &Adapter->SubmitBackingStageTicks[index], 0, 0);
            }
            for (index = 0u;
                 index < AGXW_FINAL_SYNC_PERF_SOURCE_COUNT; index++) {
                diagnostics.final_sync_source_calls[index] =
                    (uint64_t)InterlockedCompareExchange64(
                        &Adapter->FinalSyncSourceCalls[index], 0, 0);
                diagnostics.final_sync_source_ticks[index] =
                    (uint64_t)InterlockedCompareExchange64(
                        &Adapter->FinalSyncSourceTicks[index], 0, 0);
            }
        }
#define AGXW_COPY_V125_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V125_U64(heap_reserve_calls, HeapReserveCalls);
        AGXW_COPY_V125_U64(
            heap_reserve_node_scans, HeapReserveNodeScans);
        AGXW_COPY_V125_U64(
            heap_reserve_gap_scans, HeapReserveGapScans);
        AGXW_COPY_V125_U64(
            heap_reserve_free_slot_scans, HeapReserveFreeSlotScans);
        AGXW_COPY_V125_U64(
            heap_firmware_flush_calls, HeapFirmwareFlushCalls);
        AGXW_COPY_V125_U64(
            heap_firmware_flush_completions,
            HeapFirmwareFlushCompletions);
        AGXW_COPY_V125_U64(
            heap_firmware_flush_ticks, HeapFirmwareFlushTicks);
        AGXW_COPY_V125_U64(
            heap_firmware_flush_polls, HeapFirmwareFlushPolls);
        AGXW_COPY_V125_U64(
            heap_firmware_flush_objects, HeapFirmwareFlushObjects);
        AGXW_COPY_V125_U64(
            heap_firmware_flush_bytes, HeapFirmwareFlushBytes);
        AGXW_COPY_V125_U64(
            final_sync_direct_candidate_pages,
            FinalSyncDirectCandidatePages);
        AGXW_COPY_V125_U64(
            final_sync_direct_unique_pages,
            FinalSyncDirectUniquePages);
        AGXW_COPY_V125_U64(
            final_sync_direct_duplicate_pages,
            FinalSyncDirectDuplicatePages);
        AGXW_COPY_V125_U64(
            final_sync_direct_overflow_pages,
            FinalSyncDirectOverflowPages);
#undef AGXW_COPY_V125_U64
#define AGXW_COPY_V126_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V126_U64(
            read_retention_cache_lookups,
            ReadRetentionCacheLookups);
        AGXW_COPY_V126_U64(
            read_retention_cache_hits,
            ReadRetentionCacheHits);
        AGXW_COPY_V126_U64(
            read_retention_cache_misses,
            ReadRetentionCacheMisses);
        AGXW_COPY_V126_U64(
            read_retention_cache_builds,
            ReadRetentionCacheBuilds);
        AGXW_COPY_V126_U64(
            read_retention_cache_publishes,
            ReadRetentionCachePublishes);
        AGXW_COPY_V126_U64(
            read_retention_cache_build_failures,
            ReadRetentionCacheBuildFailures);
        AGXW_COPY_V126_U64(
            read_retention_cache_legacy_fallbacks,
            ReadRetentionCacheLegacyFallbacks);
        AGXW_COPY_V126_U64(
            read_retention_cache_acquire_failures,
            ReadRetentionCacheAcquireFailures);
        AGXW_COPY_V126_U64(
            read_retention_cache_hit_ranges,
            ReadRetentionCacheHitRanges);
        AGXW_COPY_V126_U64(
            read_retention_cache_hit_pages,
            ReadRetentionCacheHitPages);
        AGXW_COPY_V126_U64(
            read_retention_cache_hit_allocations,
            ReadRetentionCacheHitAllocations);
        AGXW_COPY_V126_U64(
            read_retention_cache_invalidations,
            ReadRetentionCacheInvalidations);
        AGXW_COPY_V126_U64(
            read_retention_cache_validation_retries,
            ReadRetentionCacheValidationRetries);
#undef AGXW_COPY_V126_U64
        diagnostics.auxiliary_rx_drain_calls =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->AuxiliaryRxDrainCalls, 0, 0);
        diagnostics.auxiliary_rx_empty_calls =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->AuxiliaryRxEmptyCalls, 0, 0);
        diagnostics.auxiliary_rx_fwlog_messages =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->AuxiliaryRxFwLogMessages, 0, 0);
        diagnostics.auxiliary_rx_ktrace_messages =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->AuxiliaryRxKTraceMessages, 0, 0);
        diagnostics.auxiliary_rx_stats_messages =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->AuxiliaryRxStatsMessages, 0, 0);
        diagnostics.auxiliary_rx_last_failure_status =
            InterlockedCompareExchange(
                &Adapter->AuxiliaryRxLastFailureStatus, 0, 0);
        diagnostics.auxiliary_rx_last_failure_channel =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AuxiliaryRxLastFailureChannel, 0, 0);
        diagnostics.auxiliary_rx_last_failure_subchannel =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AuxiliaryRxLastFailureSubchannel, 0, 0);
        diagnostics.auxiliary_rx_last_failure_rptr =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AuxiliaryRxLastFailureRptr, 0, 0);
        diagnostics.auxiliary_rx_last_failure_wptr =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AuxiliaryRxLastFailureWptr, 0, 0);
        diagnostics.preempt_timing_last_fence =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PreemptTimingLastFence, 0, 0);
        diagnostics.preempt_timing_last_epoch =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PreemptTimingLastEpoch, 0, 0);
        diagnostics.preempt_timing_command_qpc =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->PreemptTimingCommandQpc, 0, 0);
        diagnostics.preempt_timing_notify_qpc =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->PreemptTimingNotifyQpc, 0, 0);
        diagnostics.preempt_timing_dpc_ack_qpc =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->PreemptTimingDpcAckQpc, 0, 0);
        diagnostics.preempt_timing_retire_qpc =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->PreemptTimingRetireQpc, 0, 0);
        diagnostics.preempt_timing_max_notify_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->PreemptTimingMaxNotifyTicks, 0, 0);
        diagnostics.preempt_timing_max_retire_ticks =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->PreemptTimingMaxRetireTicks, 0, 0);
        diagnostics.tdr_reset_entry_qpc =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->TdrResetEntryQpc, 0, 0);
        diagnostics.last_gpu_completion_qpc =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->LastGpuCompletionQpc, 0, 0);
#define AGXW_COPY_V130_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V130_U64(
            direct_binding_registry_publish_pages,
            DirectBindingRegistryPublishPages);
        AGXW_COPY_V130_U64(
            direct_binding_registry_remove_pages,
            DirectBindingRegistryRemovePages);
        AGXW_COPY_V130_U64(
            direct_binding_registry_growths,
            DirectBindingRegistryGrowths);
        AGXW_COPY_V130_U64(
            direct_binding_registry_publish_failures,
            DirectBindingRegistryPublishFailures);
        AGXW_COPY_V130_U64(
            direct_binding_lookup_pages,
            DirectBindingLookupPages);
        AGXW_COPY_V130_U64(
            direct_binding_lookup_writeback,
            DirectBindingLookupWriteback);
        AGXW_COPY_V130_U64(
            direct_binding_lookup_write_combined,
            DirectBindingLookupWriteCombined);
        AGXW_COPY_V130_U64(
            direct_binding_lookup_missing,
            DirectBindingLookupMissing);
        AGXW_COPY_V130_U64(
            direct_binding_lookup_stale,
            DirectBindingLookupStale);
        AGXW_COPY_V130_U64(
            direct_binding_lookup_conflicts,
            DirectBindingLookupConflicts);
        AGXW_COPY_V130_U64(
            direct_binding_wc_publication_calls,
            DirectBindingWcPublicationCalls);
        AGXW_COPY_V130_U64(
            direct_binding_wc_ordered_pages,
            DirectBindingWcOrderedPages);
        AGXW_COPY_V130_U64(
            direct_binding_physical_dedup_pages,
            DirectBindingPhysicalDedupPages);
#undef AGXW_COPY_V130_U64
#define AGXW_COPY_V131_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V131_U64(
            allocation_shadow_copy_in_candidate_pages,
            AllocationShadowCopyInCandidatePages);
        AGXW_COPY_V131_U64(
            allocation_shadow_copy_in_unique_pages,
            AllocationShadowCopyInUniquePages);
        AGXW_COPY_V131_U64(
            allocation_shadow_copy_in_same_sync_skips,
            AllocationShadowCopyInSameSyncSkips);
        AGXW_COPY_V131_U64(
            allocation_shadow_copy_in_same_sync_skip_bytes,
            AllocationShadowCopyInSameSyncSkipBytes);
        AGXW_COPY_V131_U64(
            allocation_shadow_copy_epochs,
            AllocationShadowCopyEpochs);
#undef AGXW_COPY_V131_U64
#define AGXW_COPY_V132_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V132_U64(
            submit_uat_walk_cache_hits,
            SubmitUatWalkCacheHits);
        AGXW_COPY_V132_U64(
            submit_uat_walk_cache_misses,
            SubmitUatWalkCacheMisses);
        AGXW_COPY_V132_U64(
            submit_resolution_cache_epoch_stale,
            SubmitResolutionCacheEpochStale);
        AGXW_COPY_V132_U64(
            submit_ownership_cache_hits,
            SubmitOwnershipCacheHits);
        AGXW_COPY_V132_U64(
            submit_ownership_cache_misses,
            SubmitOwnershipCacheMisses);
        AGXW_COPY_V132_U64(
            submit_ownership_cache_stale,
            SubmitOwnershipCacheStale);
        AGXW_COPY_V132_U64(
            submit_ownership_cache_overflows,
            SubmitOwnershipCacheOverflows);
        AGXW_COPY_V132_U64(
            submit_resolution_cache_bypass_pages,
            SubmitResolutionCacheBypassPages);
        AGXW_COPY_V132_U64(
            submit_resolution_cache_epoch_restarts,
            SubmitResolutionCacheEpochRestarts);
#undef AGXW_COPY_V132_U64
#define AGXW_COPY_V133_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V133_U64(
            direct_binding_wc_local_publications,
            DirectBindingWcLocalPublications);
        AGXW_COPY_V133_U64(
            direct_binding_wc_broadcast_publications,
            DirectBindingWcBroadcastPublications);
#undef AGXW_COPY_V133_U64
#define AGXW_COPY_V134_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V134_U64(submit_va_cache_hits, SubmitVaCacheHits);
        AGXW_COPY_V134_U64(submit_va_cache_misses, SubmitVaCacheMisses);
        AGXW_COPY_V134_U64(submit_va_cache_bypasses, SubmitVaCacheBypasses);
        AGXW_COPY_V134_U64(submit_va_cache_publishes, SubmitVaCachePublishes);
        AGXW_COPY_V134_U64(
            submit_va_cache_lookup_probes, SubmitVaCacheLookupProbes);
        AGXW_COPY_V134_U64(
            submit_va_cache_publish_probes, SubmitVaCachePublishProbes);
        AGXW_COPY_V134_U64(submit_va_cache_max_probe, SubmitVaCacheMaxProbe);
        AGXW_COPY_V134_U64(
            submit_va_cache_lookup_probe_exhaustions,
            SubmitVaCacheLookupProbeExhaustions);
        AGXW_COPY_V134_U64(
            submit_va_cache_publish_probe_exhaustions,
            SubmitVaCachePublishProbeExhaustions);
        AGXW_COPY_V134_U64(
            submit_va_cache_load_rejects, SubmitVaCacheLoadRejects);
        AGXW_COPY_V134_U64(
            submit_va_cache_cached_unmapped_hits,
            SubmitVaCacheCachedUnmappedHits);
        AGXW_COPY_V134_U64(
            submit_va_cache_exact_walks, SubmitVaCacheExactWalks);
        AGXW_COPY_V134_U64(
            submit_va_cache_direct_class_hits,
            SubmitVaCacheDirectClassHits);
        AGXW_COPY_V134_U64(
            submit_va_cache_direct_class_misses,
            SubmitVaCacheDirectClassMisses);
        AGXW_COPY_V134_U64(
            submit_va_cache_direct_class_bypasses,
            SubmitVaCacheDirectClassBypasses);
        AGXW_COPY_V134_U64(
            submit_va_cache_direct_class_publishes,
            SubmitVaCacheDirectClassPublishes);
        AGXW_COPY_V134_U64(
            submit_va_cache_direct_class_slot_validations,
            SubmitVaCacheDirectClassSlotValidations);
        AGXW_COPY_V134_U64(
            submit_va_cache_exact_classifies,
            SubmitVaCacheExactClassifies);
        AGXW_COPY_V134_U64(
            submit_va_cache_occupancy_high_water,
            SubmitVaCacheOccupancyHighWater);
        AGXW_COPY_V134_U64(
            submit_va_cache_epoch_starts, SubmitVaCacheEpochStarts);
        AGXW_COPY_V134_U64(
            submit_va_cache_epoch_ends, SubmitVaCacheEpochEnds);
        AGXW_COPY_V134_U64(
            submit_va_cache_lock_restarts, SubmitVaCacheLockRestarts);
#undef AGXW_COPY_V134_U64
#define AGXW_COPY_V135_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V135_U64(
            wc_binding_certificate_lookups,
            WcBindingCertificateLookups);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_hits,
            WcBindingCertificateHits);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_misses,
            WcBindingCertificateMisses);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_publishes,
            WcBindingCertificatePublishes);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_publish_failures,
            WcBindingCertificatePublishFailures);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_invalidations,
            WcBindingCertificateInvalidations);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_hit_ranges,
            WcBindingCertificateHitRanges);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_hit_pages,
            WcBindingCertificateHitPages);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_uat_epoch_misses,
            WcBindingCertificateUatEpochMisses);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_binding_epoch_misses,
            WcBindingCertificateBindingEpochMisses);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_range_misses,
            WcBindingCertificateRangeMisses);
        AGXW_COPY_V135_U64(
            wc_binding_certificate_eligibility_rejects,
            WcBindingCertificateEligibilityRejects);
#undef AGXW_COPY_V135_U64
#define AGXW_COPY_V136_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V136_U64(
            read_range_certificate_lookups,
            ReadRangeCertificateLookups);
        AGXW_COPY_V136_U64(
            read_range_certificate_hits,
            ReadRangeCertificateHits);
        AGXW_COPY_V136_U64(
            read_range_certificate_hit_pages,
            ReadRangeCertificateHitPages);
        AGXW_COPY_V136_U64(
            read_range_certificate_misses,
            ReadRangeCertificateMisses);
        AGXW_COPY_V136_U64(
            read_range_certificate_publishes,
            ReadRangeCertificatePublishes);
        AGXW_COPY_V136_U64(
            read_range_certificate_publish_failures,
            ReadRangeCertificatePublishFailures);
        AGXW_COPY_V136_U64(
            read_range_certificate_invalidations,
            ReadRangeCertificateInvalidations);
        AGXW_COPY_V136_U64(
            read_range_certificate_shadow_epoch_misses,
            ReadRangeCertificateShadowEpochMisses);
        AGXW_COPY_V136_U64(
            read_range_certificate_submit_hits,
            ReadRangeCertificateSubmitHits);
        AGXW_COPY_V136_U64(
            read_range_certificate_full_submit_hits,
            ReadRangeCertificateFullSubmitHits);
        AGXW_COPY_V136_U64(
            read_range_certificate_stale_drops,
            ReadRangeCertificateStaleDrops);
        AGXW_COPY_V136_U64(
            read_range_certificate_occupancy_high_water,
            ReadRangeCertificateOccupancyHighWater);
#undef AGXW_COPY_V136_U64
#define AGXW_COPY_V137_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V137_U64(
            read_retention_range_certificate_lookups,
            ReadRetentionRangeCertificateLookups);
        AGXW_COPY_V137_U64(
            read_retention_range_certificate_hits,
            ReadRetentionRangeCertificateHits);
        AGXW_COPY_V137_U64(
            read_retention_range_certificate_hit_pages,
            ReadRetentionRangeCertificateHitPages);
        AGXW_COPY_V137_U64(
            read_retention_range_certificate_misses,
            ReadRetentionRangeCertificateMisses);
        AGXW_COPY_V137_U64(
            read_retention_range_certificate_stale_drops,
            ReadRetentionRangeCertificateStaleDrops);
#undef AGXW_COPY_V137_U64
#define AGXW_COPY_V138_U64(Field, Member)                                \
        diagnostics.Field = (uint64_t)InterlockedCompareExchange64(      \
            &Adapter->Member, 0, 0)
        AGXW_COPY_V138_U64(
            local_segment_eligible_allocation_count,
            LocalSegmentEligibleAllocationCount);
        AGXW_COPY_V138_U64(
            local_segment_eligible_allocation_bytes,
            LocalSegmentEligibleAllocationBytes);
        AGXW_COPY_V138_U64(
            local_segment_native_leaf_pages,
            LocalSegmentNativeLeafPages);
        AGXW_COPY_V138_U64(
            local_segment_unexpected_shadow_pages,
            LocalSegmentUnexpectedShadowPages);
        AGXW_COPY_V138_U64(
            local_segment_mixed_native_pages,
            LocalSegmentMixedNativePages);
        AGXW_COPY_V138_U64(
            local_segment_transfer_out_bytes,
            LocalSegmentTransferOutBytes);
        AGXW_COPY_V138_U64(
            local_segment_transfer_in_bytes,
            LocalSegmentTransferInBytes);
        AGXW_COPY_V138_U64(
            local_segment_transfer_map_count,
            LocalSegmentTransferMapCount);
        AGXW_COPY_V138_U64(
            local_segment_transfer_busy_rejects,
            LocalSegmentTransferBusyRejects);
        AGXW_COPY_V138_U64(
            local_segment_range_rejects,
            LocalSegmentRangeRejects);
#undef AGXW_COPY_V138_U64
        /* v52: exact AGBP bitmap census and last CreateAllocation failure. */
        AgxwFillMemoryDiagnostics(Adapter, diagnosticsOutput);
        /* v51: adoption counters + the on-demand read of the latched
         * panel-source pages (see AgxwFillAdoptionDiagnostics).  In the
         * bisect configuration the call compiles out and the adoption
         * fields of the (pre-zeroed) diagnostics stay zero. */
#if AGXW_ENABLE_SCANOUT_ADOPTION
        AgxwFillAdoptionDiagnostics(Adapter, diagnosticsOutput);
#endif
#undef diagnostics
        return STATUS_SUCCESS;
    }
    if (Query->OutputDataSize < sizeof(struct agxw_adapter_identity)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlCopyMemory(Query->pOutputData, &Adapter->Identity,
                  sizeof(struct agxw_adapter_identity));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwCapturePagingDiagnostics(
    PAGXW_ADAPTER Adapter,
    struct agxw_paging_diagnostics *Diagnostics)
{
    DXGKARG_QUERYADAPTERINFO query;

    if (Adapter == NULL || Diagnostics == NULL) {
        return;
    }
    RtlZeroMemory(&query, sizeof(query));
    RtlZeroMemory(Diagnostics, sizeof(*Diagnostics));
    query.Type = DXGKQAITYPE_UMDRIVERPRIVATE;
    query.pOutputData = Diagnostics;
    query.OutputDataSize = (UINT)sizeof(*Diagnostics);
    (VOID)AgxwQueryUmdPrivate(Adapter, &query);
}

/* ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryNumPowerComponents(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    if (Query->OutputDataSize < sizeof(UINT)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    /* Runtime component power management is not advertised in DRIVERCAPS and
     * no component-power DDIs are registered.  Zero is the complete topology,
     * not a temporary placeholder. */
    *(UINT *)Query->pOutputData = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryHistoryBufferPrecision(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGKARG_HISTORYBUFFERPRECISION *precision;
    UINT count;
    UINT index;

    if (Query->OutputDataSize <
        AGXW_NODE_COUNT * sizeof(DXGKARG_HISTORYBUFFERPRECISION)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if ((Query->OutputDataSize %
         sizeof(DXGKARG_HISTORYBUFFERPRECISION)) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    precision =
        (DXGKARG_HISTORYBUFFERPRECISION *)Query->pOutputData;
    count = Query->OutputDataSize /
        (UINT)sizeof(DXGKARG_HISTORYBUFFERPRECISION);
    for (index = 0u; index < count; index++) {
        precision[index].PrecisionBits = 64u;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryPhysicalAdapterCaps(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    const DXGK_QUERYPHYSICALADAPTERCAPSIN *in;
    DXGK_PHYSICALADAPTERCAPS *caps;

    if (Query->pInputData == NULL || Query->pOutputData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Query->InputDataSize < sizeof(DXGK_QUERYPHYSICALADAPTERCAPSIN) ||
        Query->OutputDataSize < AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    in = (const DXGK_QUERYPHYSICALADAPTERCAPSIN *)Query->pInputData;
    if (in->PhysicalAdapterIndex != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    caps = (DXGK_PHYSICALADAPTERCAPS *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* One physical adapter exposing 3D/Compute (0, also the paging node),
     * Video Decode (1), Video Encode (2), Copy (3), and Video Processing (4).
     * The physical-adapter handle is the DeviceHandle dxgkrnl supplied through
     * DXGKRNL_INTERFACE at StartDevice; synthesising any other handle would
     * break VidMm's physical-adapter identity. */
    caps->NumExecutionNodes = (WORD)AGXW_NODE_COUNT;
    caps->PagingNodeIndex = (WORD)AGXW_NODE_3D;
    caps->DxgkPhysicalAdapterHandle = Adapter->DxgkInterface.DeviceHandle;
    caps->Flags.GpuMmuSupported = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQuery64BitOnlyCaps(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_64_BIT_ONLY_CAPS *caps;
    ULONG enableWow64 = 0u;

    if (Query->OutputDataSize < sizeof(DXGK_64_BIT_ONLY_CAPS)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    caps = (DXGK_64_BIT_ONLY_CAPS *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* Default to native 64-bit-only for upstream multi-Mac kits that do not
     * stage a 32-bit x86 WoW64 UMD; enable 32-bit WoW64 only when the driver
     * package explicitly opts in via AgxwEnableWow64=1. */
    if (Adapter != NULL && Adapter->PhysicalDeviceObject != NULL &&
        AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                               L"AgxwEnableWow64", &enableWow64) &&
        enableWow64 != 0u) {
        caps->SupportsOnly64Bit = 0;
    } else {
        caps->SupportsOnly64Bit = 1;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryDisplayDriverCapsExtension(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_DISPLAY_DRIVERCAPS_EXTENSION *caps;

    if (Query->OutputDataSize <
        sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    caps = (DXGK_DISPLAY_DRIVERCAPS_EXTENSION *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* This is a mandatory WDDM 2.0 query once StartDevice publishes a
     * display source.  Zero is a complete, truthful capability set: the
     * driver supports neither secure display nor virtual modes, and the
     * forbidden NonSpecificPrimarySupport bit remains clear.  Refusing the
     * query made dxgkrnl collapse an otherwise successful StartDevice into
     * STATUS_DEVICE_CONFIGURATION_ERROR after its system context was
     * created. */
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryNodePerfData(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    struct agxw_node_perfdata_wire *data;
    struct agxw_g17_perf_snapshot perf;
    UINT32 nodeOrdinal = AGXW_NODE_3D;

    if (Query->pInputData != NULL) {
        if (Query->InputDataSize < sizeof(UINT32)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        RtlCopyMemory(&nodeOrdinal, Query->pInputData, sizeof(nodeOrdinal));
        nodeOrdinal &= 0xFFFFu;
        if (nodeOrdinal >= AGXW_NODE_COUNT) {
            return STATUS_INVALID_PARAMETER;
        }
    }
    if (Query->OutputDataSize < sizeof(*data)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    data = (struct agxw_node_perfdata_wire *)Query->pOutputData;
    RtlZeroMemory(data, Query->OutputDataSize);
    if (nodeOrdinal != AGXW_NODE_3D) {
        return STATUS_SUCCESS;
    }
    if (AgxwUsesAgx3Backend(Adapter) && AgxwG17SessionReadPerf(Adapter, &perf)) {
        data->Frequency = (ULONGLONG)perf.freq_mhz * 1000000ULL;
        data->MaxFrequency = (ULONGLONG)(perf.max_freq_mhz ? perf.max_freq_mhz : 1578u) * 1000000ULL;
        data->MaxFrequencyOC = data->MaxFrequency;
        data->Voltage = perf.voltage_mv;
        data->VoltageMax = perf.max_voltage_mv ? perf.max_voltage_mv : 1010u;
        data->VoltageMaxOC = data->VoltageMax;
    } else if (!AgxwUsesAgx3Backend(Adapter) && Adapter->InitdataPublished &&
               Adapter->InitdataAllocationCount > NTASI_AGX_INITDATA_ALLOC_HWDATA_A) {
        const PAGXW_INITDATA_ALLOCATION rec =
            &Adapter->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_A];
        if (rec->Backing.CpuAddress != NULL && rec->Backing.Size >= 0x1d4u) {
            static const uint32_t kT6000FreqMhz[7] = { 0u, 389u, 486u, 648u, 778u, 972u, 1296u };
            static const uint32_t kT6000VoltMv[7]  = { 400u, 612u, 634u, 662u, 706u, 768u, 875u };
            const uint8_t *base = (const uint8_t *)rec->Backing.CpuAddress;
            uint32_t act_ps = 0u;
            uint32_t freq_mhz = 389u;
            uint32_t volt_mv = 612u;
            KeMemoryBarrier();
            RtlCopyMemory(&act_ps, base + 0x2cu, sizeof(act_ps));
            if (act_ps < ARRAYSIZE(kT6000FreqMhz)) {
                freq_mhz = kT6000FreqMhz[act_ps];
                volt_mv = kT6000VoltMv[act_ps];
            }
            data->Frequency = (ULONGLONG)freq_mhz * 1000000ULL;
            data->MaxFrequency = (ULONGLONG)(Adapter->MeasuredParams.max_frequency_khz
                                             ? Adapter->MeasuredParams.max_frequency_khz
                                             : 1296000u) * 1000ULL;
            data->MaxFrequencyOC = data->MaxFrequency;
            data->Voltage = volt_mv;
            data->VoltageMax = 875u;
            data->VoltageMaxOC = 875u;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryAdapterPerfData(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    struct agxw_adapter_perfdata_wire *data;
    struct agxw_g17_perf_snapshot perf;
    LONG tempDeciC;

    /* dxgkrnl offers 53 bytes (boot 162): the wire prefix through
     * PowerStateOverride, without the struct's tail padding (0.20.3.0 U2a).
     * Only OutputDataSize bytes are zeroed, and the stores below lie
     * inside them. */
    if (Query->OutputDataSize <
        FIELD_OFFSET(struct agxw_adapter_perfdata_wire, PowerStateOverride) +
            sizeof(data->PowerStateOverride)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    data = (struct agxw_adapter_perfdata_wire *)Query->pOutputData;
    RtlZeroMemory(data, Query->OutputDataSize);
    if (AgxwUsesAgx3Backend(Adapter)) {
        if (AgxwG17SessionReadPerf(Adapter, &perf) && perf.gpu_power_mw > 0u) {
            /* DXGK_ADAPTER_PERFDATA.Power is in tenths of a Watt (0.1 W). */
            data->Power = (perf.gpu_power_mw + 50u) / 100u;
        } else {
            data->Power = AgxwG17RenderSmcPowerDeciW(Adapter);
        }
        data->FanRPM = AgxwG17RenderSmcFanRpm(Adapter);
        tempDeciC = AgxwG17RenderGpuTempDeciC(Adapter);
        if (tempDeciC > 0) {
            /* DXGK_ADAPTER_PERFDATA.Temperature is in tenths of a degree C. */
            data->Temperature = (ULONG)tempDeciC;
        }
    }
    data->PowerStateOverride = 1u;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryAdapterPerfDataCaps(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    struct agxw_adapter_perfdata_caps_wire *caps;

    /* dxgkrnl passes sizeof(DXGK_ADAPTER_PERFDATACAPS) == 28 bytes (packed by
     * pshpack1.h in d3dkmdt.h), without the 4-byte trailing padding of our
     * naturally aligned wire struct (32 bytes). Validate the exact wire prefix
     * through TemperatureWarning, matching AgxwQueryAdapterPerfData above. */
    if (Query->OutputDataSize <
        FIELD_OFFSET(struct agxw_adapter_perfdata_caps_wire, TemperatureWarning) +
            sizeof(caps->TemperatureWarning)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    caps = (struct agxw_adapter_perfdata_caps_wire *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);
    if (AgxwUsesAgx3Backend(Adapter)) {
        caps->MaxFanRPM = AgxwG17RenderSmcMaxFanRpm(Adapter);
        caps->TemperatureMax = 1100u;     /* 110.0 C */
        caps->TemperatureWarning = 930u;  /* 93.0 C */
    }
    return STATUS_SUCCESS;
}


/* ------------------------------------------------------------------------- */

NTSTATUS AgxwQueryAdapterInfo(PAGXW_ADAPTER Adapter,
                              const DXGKARG_QUERYADAPTERINFO *Query)
{
    NTSTATUS status;
    BOOLEAN firstPair = TRUE; /* 0.20.3.0 U2b: this (type, status) is new */
    uint32_t requested;       /* 0.20.3.0 U2c: the latch's "before" */

    if (Query->pOutputData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    requested = Adapter->Probe.qai_types_requested;

    switch (Query->Type) {
    case DXGKQAITYPE_UMDRIVERPRIVATE:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_UMDRIVERPRIVATE);
        status = AgxwQueryUmdPrivate(Adapter, Query);
        break;
    case DXGKQAITYPE_DRIVERCAPS:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_DRIVERCAPS);
        status = AgxwQueryDriverCaps(Adapter, Query);
        break;
    case DXGKQAITYPE_QUERYSEGMENT4:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_QUERYSEGMENT4);
        status = AgxwQuerySegment4(Adapter, Query);
        break;
    case DXGKQAITYPE_GPUMMUCAPS:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_GPUMMUCAPS);
        status = AgxwQueryGpuMmuCaps(Adapter, Query);
        break;
    case DXGKQAITYPE_PAGETABLELEVELDESC:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_PAGETABLELEVELDESC);
        status = AgxwQueryPageTableLevelDesc(Adapter, Query);
        break;
    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
        status = AgxwQueryNumPowerComponents(Query);
        break;
    case DXGKQAITYPE_HISTORYBUFFERPRECISION:
        status = AgxwQueryHistoryBufferPrecision(Query);
        break;
    case DXGKQAITYPE_PHYSICALADAPTERCAPS:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_PHYSICALADAPTERCAPS);
        status = AgxwQueryPhysicalAdapterCaps(Adapter, Query);
        break;
    case DXGKQAITYPE_64BITONLYCAPS:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_64BITONLYCAPS);
        status = AgxwQuery64BitOnlyCaps(Adapter, Query);
        break;
    case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION:
        agxw_probe_note_query(
            &Adapter->Probe,
            AGXW_PROBE_QAI_DISPLAY_DRIVERCAPS_EXTENSION);
        status = AgxwQueryDisplayDriverCapsExtension(Query);
        break;
    case AGXW_QAI_NODEPERFDATA:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_NODEPERFDATA);
        status = AgxwQueryNodePerfData(Adapter, Query);
        break;
    case AGXW_QAI_ADAPTERPERFDATA:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_ADAPTERPERFDATA);
        status = AgxwQueryAdapterPerfData(Adapter, Query);
        break;
    case AGXW_QAI_ADAPTERPERFDATA_CAPS:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_ADAPTERPERFDATA_CAPS);
        status = AgxwQueryAdapterPerfDataCaps(Adapter, Query);
        break;
    case AGXW_QAI_GPUVERSION:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_GPUVERSION);
        status = AgxwQueryGpuVersion(Adapter, Query);
        break;
    default:
        /* Refuse rather than zero-fill: a zero-filled cap block reads as a
         * definite "no" for capabilities we have not considered. */
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_OTHER);
        agxw_probe_note_unsupported_query(
            &Adapter->Probe, (uint32_t)Query->Type);
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    if (status == STATUS_BUFFER_TOO_SMALL) {
        /* dxgkrnl offered a smaller struct than our pinned WDK declares: the
         * running OS and our headers disagree, which is worth knowing exactly
         * once rather than inferring from a start failure. */
        Adapter->Probe.undersized_output_buffers++;
    }

    agxw_probe_note_query_call(&Adapter->Probe, (uint32_t)Query->Type,
                               Query->InputDataSize, Query->OutputDataSize,
                               (int32_t)status);

    /* G17 render: each adapter-info query's (type, status) pair is journaled
     * and flushed the first time it is seen, so a start that dxgkrnl
     * abandons still shows how far its queries got. A repeated pair is only
     * counted (query_call_count above): dxgkrnl repeats its interval queries
     * many times a second (0.20.3.0 U2b). */
    if (AgxwUsesAgx3Backend(Adapter)) {
        firstPair = AgxwG17RenderJournalQueryFirst(
            Adapter, (ULONG)Query->Type, (LONG)status);
        if (firstPair) {
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_QUERY_ADAPTER_INFO,
                                 NT_SUCCESS(status) ? AGXW_G17_REASON_OK
                                                    : AGXW_G17_REASON_NOT_READY,
                                 (LONG)status, 0u,
                                 (ULONGLONG)(ULONG)Query->Type |
                                     ((ULONGLONG)Query->OutputDataSize << 32));
            /* Unthrottled: the start-time queries land within a millisecond
             * of START, inside the once-a-second flush window (boot 86 lost
             * them). */
            AgxwG17RenderJournalUrgent(Adapter);
        }
        /* Kept for every query (design B3): non-urgent, it writes a dirty
         * journal header at most once a second and does no key flush. */
        AgxwG17RenderFlushJournal(Adapter);
    }

    /* 0.20.3.0 U2c, the latch: a query type seen for the first time is
     * written at once at every diagnostics level (LIFECYCLE), so bit 0
     * (UMDRIVERPRIVATE, the hard-stop sign) reaches the registry by itself
     * when a user-mode driver first opens the adapter. At most one write per
     * type bit per adapter life; it is this query's only write. */
    if (Adapter->Probe.qai_types_requested != requested) {
        AgxwWriteProbeResult(Adapter, &Adapter->Probe,
                             AGXW_DIAG_PERSIST_LIFECYCLE);
        if (!NT_SUCCESS(status) && status != STATUS_NOT_SUPPORTED) {
            (VOID)AgxwG17RenderQueryFailureWriteDue(Adapter, TRUE);
        }
        return status;
    }

    /* Normal query state remains in the adapter and is persisted only during
     * an explicit FULL forensic run. A failing query remains exceptional and
     * is written even when ordinary persistence is disabled: on its first
     * (type, status), then at most once a second (0.20.3.0 U2c), so a
     * repeating failure does not storm the registry. */
    if (NT_SUCCESS(status) || status == STATUS_NOT_SUPPORTED) {
        AgxwWriteProbeResult(Adapter, &Adapter->Probe,
                             AGXW_DIAG_PERSIST_SUCCESS);
    } else if (AgxwG17RenderQueryFailureWriteDue(Adapter, firstPair)) {
        AgxwWriteProbeResult(Adapter, &Adapter->Probe,
                             AGXW_DIAG_PERSIST_FAILURE);
    }
    return status;
}
