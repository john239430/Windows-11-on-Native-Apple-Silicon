/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <storport.h>

#include "AppleNvmeBlockCore.h"
#include "AppleNvmeControllerCore.h"
#include "AppleNvmeHibernateCore.h"
#include "AppleNvmePrpCore.h"
#include "AppleNvmeScsiPolicyCore.h"
#include "AppleNvmeTelemetry.h"
#include "../AppleDart/AppleSartRuntimeCore.h"
#include "../AppleRtkit/AppleRtkitRuntimeCore.h"

#define APPLE_NVME_MAILBOX_OFFSET       0x8000u
#define APPLE_NVME_MAILBOX_REQUIRED     0x8840u
#define APPLE_NVME_POSTOFFICE_MIN_SIZE  0x80u
#define APPLE_NVME_T8152_CPU_REQUIRED   0x100u
#define APPLE_NVME_NVME_REQUIRED        0x28124u
#define APPLE_NVME_T8152_NVME_REQUIRED  0x28140u
/* Mu publishes reg[9] from an ASC wrapper v6 `nvme-secure-bar` node as the
 * fourth ACPI memory range.  Require the complete firmware-described BAR so
 * a truncated resource can never be mistaken for this hardware contract. */
#define APPLE_NVME_NVME_CTRL_REQUIRED   0x10000u
#define APPLE_NVME_SART_V02_REQUIRED    0x80u
#define APPLE_NVME_SART_V3_REQUIRED     0xc0u
#define APPLE_NVME_SART_V4_REQUIRED     0x100u
#define APPLE_NVME_PMGR_RESET_REQUIRED  0x4u
/* One 4 KiB page covers every pmgr_east ANS domain word: the block base is
 * page-aligned and the largest offset in ntasi_ans_pmgr_power_sequence[] is
 * 0x410. Mapping the page and indexing it removes any dependence on a mapper
 * preserving an unaligned physical base. */
#define APPLE_NVME_PMGR_PAGE_SIZE       0x1000u
/* Bounded wait for PS_ACTUAL to reach PS_TARGET after the reset deassert, in
 * 1 us polls. m1n1's pmgr_set_mode uses a 100 us budget (src/pmgr.c); this is
 * two orders of magnitude more generous and still bounded. */
#define APPLE_NVME_PMGR_SETTLE_POLLS    10000u
/*
 * Domain identity, ordering, and the ACPI _CRS resource mapping all come
 * from ntasi_ans_pmgr_power_sequence[] in AppleNvmeCore.h -- there is
 * deliberately no second copy of that table here.
 */
#define APPLE_NVME_PMGR_DOMAIN_COUNT    NTASI_ANS_PMGR_DOMAIN_COUNT
/*
 * The four apertures that live behind the ANS power domains, named so a
 * refused access can be reported as a register rather than as a pointer.
 * Encoded into the high byte of pmgr_gate_first_blocked; APPEND ONLY.
 */
#define APPLE_NVME_MMIO_BLOCK_ASC       1u
#define APPLE_NVME_MMIO_BLOCK_MAILBOX   2u
#define APPLE_NVME_MMIO_BLOCK_NVME      3u
#define APPLE_NVME_MMIO_BLOCK_SART      4u
#define APPLE_NVME_DMA_POOL_SIZE        (16u * 1024u * 1024u)
/*
 * Crash StorPort cannot allocate the normal 16 MiB common buffer.  Reserve a
 * small, physically contiguous dump region during the live boot instead.
 * 128 KiB covers the current worst-case controller layout even when the
 * region begins 12 KiB short of the required 16 KiB queue alignment:
 * separate admin/I/O SQs, CQs and TCBs, two PRP-list pages, and Identify.
 * The dump path adopts the already-running RTKit session and therefore never
 * allocates crashlog/syslog/IOReport buffers from this region.
 */
#define APPLE_NVME_DUMP_POOL_MIN_SIZE   (128u * 1024u)
#define APPLE_NVME_DUMP_POOL_ALIGNED_MIN (112u * 1024u)
#define APPLE_NVME_DUMP_POOL_SIZE       (256u * 1024u)
#define APPLE_NVME_DUMP_BOUNCE_SIZE     (64u * 1024u)
#define APPLE_NVME_MAX_TRANSFER         (1024u * 1024u)
#define APPLE_NVME_MAX_BREAKS           257u
#define APPLE_NVME_PRP_LIST_PAGES       2u
#define APPLE_NVME_ASYNC_MAX_SLOTS      64u
#define APPLE_NVME_ASYNC_COMP_RING      128u
#define APPLE_NVME_ASYNC_COMP_MASK      (APPLE_NVME_ASYNC_COMP_RING - 1u)
#define APPLE_NVME_POLL_LIMIT           2000000u
#define APPLE_NVME_DUMP_POLL_LIMIT      1000000u
#define APPLE_NVME_ASC_STOP_SETTLE_POLLS 1000u
#define APPLE_NVME_NAMESPACE_ID         1u

enum apple_nvme_profile {
    AppleNvmeProfileInvalid = 0,
    AppleNvmeProfileT8015Sart0,
    AppleNvmeProfileModernSart2,
    AppleNvmeProfileModernSart3,
    AppleNvmeProfileModernSart4,
};

/*
 * THE ANS-BLOCK PROBE -- ten registers, read at two moments, so "did the
 * ps_ans2 reset do anything at all" stops being an inference.
 *
 * MEASURED 2026-08-01 (0.18.0.0, J414s): nvme_boot_status read
 * NTASI_ANS_BOOT_STATUS_OK BEFORE this driver touched anything AND again after
 * a ps_ans2 assert/deassert that reported converged.  Exactly two things can
 * produce that, and they have opposite fixes:
 *
 *   A. the reset is not reaching the ANS block at all (wrong word, wrong bit,
 *      or a domain whose reset line does not run to this block), so the
 *      coprocessor is still in whatever state the previous stage left it and
 *      will never re-send HELLO; or
 *   B. the reset IS reaching the block and BOOT_STATUS simply survives it,
 *      because the NVMe register file sits outside the ps_ans2 reset domain or
 *      the register is retained -- in which case the OK reading is stale
 *      evidence of iBoot's ANS boot and says nothing about this one.
 *
 * One post-mortem sample of one register cannot separate those.  Ten registers
 * sampled at entry and again immediately after the deassert can: if NOTHING
 * moves the reset is inert (A); if the ASC control block moves and the NVMe
 * front end does not, the reset is real and the NVMe side is outside it (B).
 *
 * Reads only.  Every member is 32-bit MMIO on an aperture the caller has
 * already proven readable.
 */
struct apple_nvme_ans_probe {
    ULONG AscCpuControl;
    ULONG AscCpuStatus;
    ULONG AscA2iControl;
    ULONG AscI2aControl;
    ULONG NvmeBootStatus;
    ULONG NvmeCc;
    ULONG NvmeCsts;
    ULONG NvmeLinearSqCtrl;
    ULONG NvmeUnknownCtrl;
    ULONG NvmeMaxPendCmds;
};

typedef struct _APPLE_NVME_DMA_POOL {
    PUCHAR Base;
    ULONGLONG PhysicalBase;
    ULONG Size;
    ULONG Offset;
} APPLE_NVME_DMA_POOL, *PAPPLE_NVME_DMA_POOL;

typedef struct _APPLE_NVME_ADAPTER {
    PUCHAR CpuBase;
    PUCHAR MailboxBase;
    PUCHAR MailboxMappingBase;
    PUCHAR NvmeBase;
    PUCHAR NvmeCtrlBase;
    PUCHAR SartBase;
    PUCHAR PmgrPowerBase[APPLE_NVME_PMGR_DOMAIN_COUNT];
    /* Physical addresses, retained so bring-up can validate them pre-write. */
    ULONGLONG PmgrPowerPhysical[APPLE_NVME_PMGR_DOMAIN_COUNT];
    ULONGLONG MailboxAperturePhysical;
    ULONG CpuLength;
    ULONG MailboxLength;
    ULONG NvmeLength;
    ULONG NvmeCtrlLength;
    ULONG SartLength;
    ULONG PmgrPowerLength[APPLE_NVME_PMGR_DOMAIN_COUNT];
    enum apple_nvme_profile Profile;
    const struct ntasi_ans_pmgr_soc_layout *PmgrSoc;
    const struct ntasi_ans_hw *NvmeHw;
    const struct ntasi_asc_hw *AscHw;
    const struct ntasi_sart_params *SartParams;

    APPLE_NVME_DMA_POOL Pool;
    struct ntasi_ans_queue_memory AdminMemory;
    struct ntasi_ans_queue_memory IoMemory;
    struct ntasi_ans_prp_list_page PrpLists[APPLE_NVME_PRP_LIST_PAGES];
    struct ntasi_ans_dma_segment DmaSegments[APPLE_NVME_MAX_BREAKS];
    struct ntasi_asc_transport Asc;
    struct ntasi_rtkit_runtime Rtkit;
    struct ntasi_sart_runtime Sart;
    struct ntasi_ans_controller Controller;
    struct ntasi_ans_block_device BlockDevice;
    struct ntasi_apple_nvme_scsi_policy ScsiPolicy;

    BOOLEAN ResourcesMapped;
    /*
     * The crash-dump image is a separate copy of this miniport, entered above
     * PASSIVE_LEVEL with no normal PnP services.  Keep the mode in adapter
     * state so every callback can refuse normal-only work (passive init,
     * RTKit allocation, bus restart, and interrupt synchronization).
     */
    BOOLEAN CrashDumpMode;
    UCHAR DumpMode;
    PUCHAR DumpBounceBuffer;
    ULONGLONG DumpBounceDma;
    ULONG DumpBounceSize;
    ULONG DumpPollCounter;
    /*
     * Hibernation (S4), opt-in through the "hiber=1" DriverParameter token.
     * HiberOptIn: the live copy may quiesce for S4 and hands DumpContext to its
     * dump copies; a dump copy accepts DumpMode HIBER/RESUME.
     * HibernateQuiesced: a Hibernate D3 stopped only the NVMe front end (RTKit,
     * ASC and SART stay live for the hiber copy); the next D0 or
     * ScsiRestartAdapter decides between an in-place restart and a full start.
     */
    BOOLEAN HiberOptIn;
    BOOLEAN HibernateQuiesced;
    UCHAR DumpFenceSource;
    ULONG HibernateQuiesceCount;
    ULONG HibernateRestartInPlaceCount;
    ULONG HibernateFullStartCount;
    struct ntasi_apple_nvme_dump_context DumpContext;
    /*
     * HwPassiveInitialize was entered, i.e. bring-up actually ran.
     *
     * THIS MUST BE ADAPTER STATE, NOT A BIT OR'ED INTO THE RECORD.
     * AppleNvmeHwPassiveInitialize used to set
     * APPLE_NVME_START_FLAG_PASSIVE_INIT_ENTERED directly on
     * StartTelemetry.flags, and CaptureStartTelemetry() rebuilds that whole
     * word from adapter booleans (`flags = 0` then re-derive) -- so the bit was
     * erased by the very next capture.  The measured 2026-08-01 J414s record
     * has flags 0x23c with the bit CLEAR while start_status is a stage-12
     * RTKit timeout, which is only reachable from inside StartHardware; the
     * offline decoder therefore reported "HwPassiveInitialize was never
     * entered" for a record written from inside it.
     */
    BOOLEAN PassiveInitEntered;
    BOOLEAN HardwareReady;
    BOOLEAN Fatal;
    BOOLEAN Stopping;
    /*
     * MMIO-safety gates.  On this SoC a load from a power-gated block does not
     * return a value -- it stalls the fabric with no bugcheck and no further
     * output -- so nothing may read ASC/mailbox/SART/NVMe apertures until the
     * ANS power domains are known good.  PmgrLayoutValidated says the _CRS
     * PMGR addresses were proven to be the T602x pmgr_east ANS domain words
     * (so the PMGR words themselves may be read); PmgrDomainsActive says every
     * domain in ntasi_ans_pmgr_power_sequence[] is powered (so device MMIO may
     * be read).  Profiles without PMGR resources set both at bring-up start.
     * SARTv3 on firmware that publishes the PMGR words as _DSD instead of
     * _CRS opens only PmgrDomainsActive: there is nothing mapped to read, so
     * the layout was never proven and the telemetry path must not try.
     */
    BOOLEAN PmgrLayoutValidated;
    BOOLEAN PmgrDomainsActive;
    /*
     * Whether firmware described the four PMGR power-state words as _CRS
     * resources at all.  Mu stopped doing so on 2026-07-30 (AcpiPlatform.c,
     * "NTAS2003 must not claim PMGR words inside KBL0's page"): all four live
     * inside the 4 KiB page NTAS0051/KBL0 already claims exclusively, so two
     * _STA=0x0F devices were asking the OS resource arbiter for the same
     * bytes.  They are published as _DSD data now, and NTAS2003's _CRS carries
     * three memory ranges, not seven.  A miniport cannot map _DSD addresses,
     * so on that firmware this driver runs without the PMGR bring-up -- see
     * the comment in MapResources for why that is safe here and why refusing
     * to start was not.
     */
    BOOLEAN PmgrResourcesPresent;
    /*
     * The ps_ans2 power-state word was NOT in _CRS and was mapped from the
     * compiled-in T602x pmgr_east address instead, so the ANS2 reset the two
     * reference implementations perform is reachable anyway.
     *
     * THIS IS THE ONE PMGR WORD THIS DRIVER WILL EVER DERIVE, and it is
     * derived rather than trusted: the address is
     * NTASI_ANS_PMGR_T602X_EAST_BASE + NTASI_ANS_PMGR_OFFSET_ANS2, a constant
     * confirmed against live J414s hardware over the m1n1 proxy on 2026-07-30
     * and written by Mu's own AppleAnsPmgrResetDomain() on every ANS boot.
     * Because it is generated rather than read from firmware, the failure mode
     * ntasi_ans_pmgr_validate_layout() exists to catch -- a firmware base that
     * lands on ps_dcs_09/ps_dcs_10, the always-on DRAM controllers -- cannot
     * occur here.  The other three domains stay unmapped: they are a bring-up
     * safety net that this silicon does not need (iBoot leaves them ACTIVE),
     * whereas the ANS2 reset is a bring-up REQUIREMENT.
     */
    BOOLEAN PmgrAns2Derived;
    /*
     * The derived ANS2 word was mapped with MmMapIoSpace rather than
     * StorPortGetDeviceBase, so it must be released with MmUnmapIoSpace.
     * Passing an MmMapIoSpace pointer to StorPortFreeDeviceBase (or the
     * reverse) is a leak at best.
     */
    BOOLEAN PmgrAns2MappedByMm;
    /*
     * ALL FOUR pmgr_east ANS domain words were put through
     * ntasi_ans_pmgr_validate_layout() and accepted, so the bring-up sequence
     * may WRITE them -- not just ANS2.
     *
     * This is the gate that replaces "only ANS2 may ever be written when the
     * addresses were derived".  That rule existed because a wrong PMGR block
     * base lands on ps_dcs_09/ps_dcs_10, the always-on DRAM controllers; but
     * validate_layout() is precisely the check that catches a wrong base, and
     * refusing to write the other three ALSO meant refusing to power them.
     * Measured 2026-08-01 on the `ans-live` profile: with nothing else
     * powering ANS, the first SART read took a synchronous external abort
     * (ESR 0x92000010, FAR 0x34bc50010).  The domains have to be brought up by
     * this driver, so the words have to be writable -- with the same proof of
     * identity the _CRS path always required.
     */
    BOOLEAN PmgrAllDomainsValidated;
    /* enum apple_nvme_ans2_derive_status -- WHICH gate decided, not just
     * whether one did.  See the long comment in AppleNvmeTelemetry.h. */
    ULONG Ans2DeriveStatus;
    ULONGLONG Ans2DerivedPhysical;
    BOOLEAN Ans2MapStorPortNull;
    BOOLEAN Ans2MapFallbackNull;
    /* The _CRS geometry exactly as MapResources saw it. Published so a
     * fingerprint mismatch is checkable offline instead of costing a boot. */
    ULONGLONG AscAperturePhysical;
    ULONGLONG NvmeAperturePhysical;
    ULONGLONG NvmeCtrlAperturePhysical;
    ULONGLONG SartAperturePhysical;
    ULONG AccessRangeMemoryMask;
    ULONG PmgrWordUsable;
    /*
     * The pmgr_east PAGE, mapped once, with the per-domain offsets applied by
     * this driver rather than by a mapper.  ps_ans2 sits 0x1a8 into its page
     * and the v4 build asked MmMapIoSpace for 4 bytes at that unaligned
     * physical address; if the returned VA did not carry the offset, every
     * access landed on 0x290280000 -- a different domain.  Mapping the page
     * and indexing it here makes that unrepresentable.
     */
    PUCHAR PmgrPageBase;
    ULONGLONG PmgrPagePhysical;
    PUCHAR PmgrAuxPageBase;
    ULONGLONG PmgrAuxPagePhysical;
    BOOLEAN PmgrAuxMappedByMm;
    ULONG PmgrDeriveFlags;
    ULONG PmgrAns2VaOffset;
    /* ps_ans2 sampled at the two points that decide the diagnosis: after the
     * bounded post-deassert settle, and at the instant the run bit is let go. */
    ULONG Ans2WordSettled;
    ULONG Ans2WordAtBoot;
    ULONG Ans2SettlePolls;
    int Ans2SettleStatus;
    /* APPLE_NVME_RELEASE_FLAG_* -- how the run bit was written and what the
     * core did next. Accumulated across the attempt, so the settle-ran bit
     * survives into the record even though the settle happens well before the
     * release it is reported next to. */
    ULONG AscReleaseFlags;
    /* The last-instant release gate: what the domain looked like when we got
     * there, how long it took to settle, and where it ended up. */
    ULONG Ans2WordAtGateEntry;
    ULONG Ans2WordAfterBoot;
    ULONG Ans2ReleaseGatePolls;
    int Ans2ReleaseGateStatus;
    /* enum ntasi_ans_pmgr_power_status from the genpd-equivalent
     * power-on, or APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED. */
    int Ans2PowerOnStatus;
    /* The exact VA each reader dereferenced, and what the gate extracted at
     * the instant it compared. Published so "same address" is a measurement
     * rather than an assumption about two code paths. */
    ULONGLONG Ans2GateVa;
    ULONGLONG Ans2SweepVa;
    ULONG Ans2GateExtracted;
    ULONG Ans2SweepWord;
    /* The ps_ans2 sample taken AFTER the run-bit write, with its own VA and
     * its own extraction from one read. Supersedes Ans2WordAtBoot, which has
     * reported a value no gate ever observed on three consecutive runs. */
    ULONGLONG Ans2AfterReleaseVa;
    ULONG Ans2AfterReleaseWord;
    ULONG Ans2AfterReleaseExtracted;
    /*
     * ANS state as INHERITED, sampled once per StartHardware attempt right
     * after ntasi_asc_init_variant() and before ASC-cold-stop touches the run
     * bit.  Without it the post-failure ASC/NVMe values cannot be interpreted:
     * asc_cpu_control reads 0x10 at every RTKit-boot failure because
     * ntasi_rtkit_runtime_boot() set that bit itself, and BOOT_STATUS reading
     * NTASI_ANS_BOOT_STATUS_OK is meaningless unless it is known whether it
     * already read OK before the driver did anything.
     */
    BOOLEAN EntrySampled;
    ULONG EntryAscCpuControl;
    ULONG EntryAscCpuStatus;
    ULONG EntryAscI2aControl;
    ULONG EntryAscA2iControl;
    ULONG EntryNvmeBootStatus;
    ULONG EntrySartEntryCounts;
    /*
     * The ten-register probe at its two moments, and what it proves.
     * AnsResetEffectMask is APPLE_NVME_ANS_PROBE_* -- one bit per register,
     * set when the value CHANGED across the ps_ans2 reset.  Its emptiness is
     * the finding, not its contents.
     */
    struct apple_nvme_ans_probe EntryProbe;
    struct apple_nvme_ans_probe AfterResetProbe;
    /*
     * THE PRE-FLIGHT: the four PMGR words read BEFORE and AFTER the bring-up
     * sequence and BEFORE the first device-aperture access.
     *
     * A PMGR read cannot fault -- the pmgr_east block is always on, which is
     * exactly why the driver is allowed to read the domain words while it is
     * still forbidden to touch SART/ASC/NVMe.  So "is this domain powered" is
     * answerable without risking the abort that answering it the other way
     * costs a boot.
     */
    ULONG PmgrPreflightBefore[APPLE_NVME_PMGR_DOMAIN_COUNT];
    ULONG PmgrPreflightAfter[APPLE_NVME_PMGR_DOMAIN_COUNT];
    /* Bit i (domain id) set when that domain read PS_ACTUAL == ACTIVE in the
     * corresponding pre-flight, and when BIT(11) was set. */
    ULONG PmgrPreflightBeforeMask;
    ULONG PmgrPreflightAfterMask;
    ULONG PmgrPreflightParentOffMask;
    /* enum apple_nvme_pmgr_preflight_status. */
    int PmgrPreflightStatus;
    /* enum ntasi_ans_pmgr_domain_id of the first domain that refused, or
     * APPLE_NVME_PMGR_DOMAIN_COUNT when every one came up. */
    ULONG PmgrPreflightFailedDomain;
    /*
     * THE LEAF GATE'S OWN EVIDENCE.
     *
     * Every ASC/mailbox/NVMe/SART accessor now asks AnsMmioPermitted() before
     * it dereferences anything, so "no ANS-domain MMIO can precede a confirmed
     * power-on" is a property of the accessors rather than of the order the
     * stages happen to run in.  These two fields are what say the gate ever
     * had to act:
     *
     *   PmgrGateBlockedMmio  -- how many accesses it refused this attempt.
     *                           NON-ZERO IS THE HEADLINE.  It means code
     *                           reached a device register while the domains
     *                           were unproven, i.e. the exact load that took
     *                           the 2026-08-01 external abort was attempted
     *                           and returned instead of killing the machine.
     *   PmgrGateFirstBlocked  -- (block << 24) | offset of the FIRST refusal,
     *                           so the register that would have aborted is
     *                           named rather than guessed.  Blocks are the
     *                           APPLE_NVME_MMIO_BLOCK_* constants.
     */
    ULONG PmgrGateBlockedMmio;
    ULONG PmgrGateFirstBlocked;
    /*
     * THE MAPPING, PROVEN RATHER THAN ASSUMED -- APPLE_NVME_APERTURE_* bits.
     *
     * 2026-08-02: the reproduced `ans-live` abort reported FAR 0x34bc50010,
     * which is the SART's PHYSICAL base + 0x10, and m1n1 printed "stage 1
     * translation failed at VA 0x34bc50010".  That is consistent with a
     * second, entirely different defect -- a physical address dereferenced as
     * a pointer -- and the record could not tell the two apart.
     *
     * It is NOT what happened (the faulting register held a kernel VA, and a
     * different one on each boot), but "we checked the register dump" is not a
     * property of the driver.  These bits make the distinction structural:
     * each aperture is proven non-NULL, proven to be a kernel-mode virtual
     * address, and proven to carry its physical intra-page offset, BEFORE
     * anything may dereference it.
     */
    ULONG ApertureMapFlags;
    ULONG AnsResetEffectMask;
    ULONG AnsResetProbeFlags;
    /* enum ntasi_rtkit_boot_mode as actually handed to the runtime. */
    ULONG RtkitBootMode;
    /*
     * Which of apple.c:1084-1121's two bring-up shapes this attempt took, and
     * what the ps_ans2 reset did.  Kept in the adapter so the record survives
     * the second boot attempt overwriting the live RTKit trace.
     */
    BOOLEAN AscWarmPath;
    ULONG RtkitBootPath; /* enum apple_nvme_rtkit_boot_path */
    ULONG RtkitBootAttempts;
    int RtkitFirstStatus;
    ULONG RtkitFirstBootStep;
    BOOLEAN Ans2ResetPerformed;
    int Ans2ResetStatus;
    ULONG Ans2WordBefore;
    ULONG Ans2WordAfter;
    volatile LONG InterruptClaims;
    volatile LONG InterruptPendingObservations;
    ULONG PmgrTelemetryDomain;
    ULONG PmgrTelemetryLastRead;
    ULONG PmgrTelemetryLastWrite;
    ULONG PmgrTelemetryReads;
    ULONG PmgrTelemetryWrites;

    /*
     * Desktop-readable start telemetry. Kept in the adapter (not on the stack)
     * so that HwFindAdapter can record what it saw and StartHardware can add
     * to it later, and so the whole record survives a ScsiRestartAdapter that
     * re-enters StartHardware. See AppleNvmeTelemetry.h for the layout and for
     * why a StorPort miniport can nonetheless reach PLUGPLAY_REGKEY_DRIVER.
     */
    struct apple_nvme_start_telemetry_v1 StartTelemetry;

    /*
     * Async interrupt-driven QD<=64 full-duplex I/O state (normal mode only;
     * CrashDumpMode stays on the synchronous tag-0 path inside DumpRegion).
     */
    volatile LONG AsyncIoActive;
    ULONG AsyncSlotCount;
    volatile LONG64 AsyncFreeMask;
    volatile LONG AsyncInFlightCount;
    ULONG AsyncSubmitCount;
    struct ntasi_ans_prp_list_page
        AsyncPrpLists[APPLE_NVME_ASYNC_MAX_SLOTS][APPLE_NVME_PRP_LIST_PAGES];
    PSCSI_REQUEST_BLOCK AsyncSlotSrb[APPLE_NVME_ASYNC_MAX_SLOTS];
    BOOLEAN AsyncSlotIsFlush[APPLE_NVME_ASYNC_MAX_SLOTS];
    STOR_DPC AsyncCompDpc;
    struct ntasi_ans_io_completion AsyncCompRing[APPLE_NVME_ASYNC_COMP_RING];
    volatile LONG AsyncCompHead;
    volatile LONG AsyncCompTail;
    volatile LONG AsyncCompDraining;

    /*
     * Cached NVMe Identify / SMART payloads and dedicated 4 KiB Admin DMA
     * scratch page for IOCTL_STORAGE_QUERY_PROPERTY (ProtocolTypeNvme).
     * Populated non-fatally during normal StartHardware; unused in CrashDumpMode.
     */
    PVOID AdminScratchBuffer;
    ULONGLONG AdminScratchDma;
    volatile LONG AdminCommandBusy;
    UCHAR IdentifyController[NTASI_ANS_IDENTIFY_DATA_SIZE];
    UCHAR IdentifyNamespace[NTASI_ANS_IDENTIFY_DATA_SIZE];
    UCHAR SmartLog[NTASI_ANS_SMART_LOG_SIZE];
    BOOLEAN HasIdentifyController;
    BOOLEAN HasIdentifyNamespace;
    BOOLEAN HasSmartLog;
} APPLE_NVME_ADAPTER, *PAPPLE_NVME_ADAPTER;

DRIVER_INITIALIZE DriverEntry;
HW_FIND_ADAPTER AppleNvmeHwFindAdapter;
HW_INITIALIZE AppleNvmeHwInitialize;
HW_PASSIVE_INITIALIZE_ROUTINE AppleNvmeHwPassiveInitialize;
HW_STARTIO AppleNvmeHwStartIo;
HW_INTERRUPT AppleNvmeHwInterrupt;
HW_DPC_ROUTINE AppleNvmeAsyncCompletionDpc;
HW_RESET_BUS AppleNvmeHwResetBus;
HW_ADAPTER_CONTROL AppleNvmeHwAdapterControl;
