/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifi.h"
#include "AppleBcmWifiSignedBoot.h"

/*
 * BCryptGenRandom() is the seed source for the 0x100-byte random rTLV
 * (pcie.c:1951-1970, upstream's get_random_bytes()). Chosen over the two
 * alternatives on purpose:
 *
 *   - RtlRandomEx() is a linear-congruential PRNG. It is not cryptographic,
 *     and the doc for this step says "cryptographic random-seed rTLV"
 *     (drivers/AppleBcmWifi/README.md step 5).
 *   - SystemPrng() is exported from ksecdd.lib as well, but it is a C++
 *     -mangled export (?SystemPrng@@YAHPEAE_K@Z) with no public prototype in
 *     the pinned WDK headers, so calling it would mean declaring it here from
 *     an observed decoration -- exactly the kind of unverifiable constant this
 *     driver refuses elsewhere.
 *
 * BCRYPT_USE_SYSTEM_PREFERRED_RNG needs no algorithm handle and is documented
 * as callable at PASSIVE_LEVEL, which is where EvtDevicePrepareHardware runs.
 * The import comes from ksecdd.lib (verified present in the pinned WDK at
 * Lib/10.0.26100.0/km/ARM64/ksecdd.lib, exporting BCryptGenRandom).
 */
#include <bcrypt.h>
#include <ntstrsafe.h>

#include <string.h>

#define HW_LOG(_level, _format, ...)                                          \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_level), "AppleBcmWifi(hw): " _format,    \
               __VA_ARGS__)

/* ==========================================================================
 * Small helpers
 * ========================================================================== */

static VOID
AppleBcmWifiStallMs(ULONG Milliseconds)
{
    LARGE_INTEGER interval;

    interval.QuadPart = -((LONGLONG)Milliseconds * 10 * 1000);
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static ULONG
AppleBcmWifiElapsedMs(ULONG64 Start100ns)
{
    ULONG64 now = KeQueryInterruptTime();

    if (now <= Start100ns)
        return 0u;
    return (ULONG)((now - Start100ns) / 10000ULL);
}

static VOID
AppleBcmWifiHwClearPmeStatus(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context);

/*
 * ==========================================================================
 * THE ALIGNMENT BACKSTOP, AND THE BUGCHECK THAT BOUGHT IT.
 * ==========================================================================
 *
 * MEASURED, 2026-08-01, driver 0.12.0.0, first boot after the signed-boot
 * work landed:
 *
 *   SYSTEM_THREAD_EXCEPTION_NOT_HANDLED (0x7E)
 *   Arg1 0xffffffff80000002   STATUS_DATATYPE_MISALIGNMENT
 *   Arg2 0xfffff802b78afa5c   AppleBcmWifi.sys + 0xfa5c
 *
 *   14000fa58: ldr w8, [sp, #0x6c]
 *   14000fa5c: str w8, [x9]        <-- FAULTED
 *
 * On ARM64 a BAR mapping is Device memory, where a 32-bit store to an address
 * that is not 4-byte aligned is an alignment fault, not a slow access. The
 * whole machine went down at device start, which for a driver that starts
 * during boot is a boot-loop risk.
 *
 * ON READING THE SYMBOL, AND WHY IT WAS MISLEADING. llvm-symbolizer resolved
 * 0xfa5c to AppleBcmWifiBackplaneWrite32 with no line number ("??:0:0"). The
 * image carries ZERO COFF symbols, so the symbolizer was matching the nearest
 * preceding PUBLIC symbol -- and every static function in this file is
 * invisible to it. Disassembling the containing function shows it begins at
 * +0xf9d4 with `sub sp, sp, #0x70`, takes (x0 = base, w1 = offset,
 * w2 = value), computes x8 = x0 + w1 and stores: that is HwWrite32 itself,
 * which is SHARED by the BAR0 backplane writers and by every BAR2/TCM writer.
 * So "a caller passed AppleBcmWifiBackplaneWrite32 an unaligned address" was
 * not what happened; the shared helper simply has no symbol of its own.
 *
 * THE ACTUAL CALLER was the new TcmZero() step-7 clear:
 *
 *     TcmZero(Context, layout.clear_address, layout.clear_length)
 *     clear_address = RamBase + FirmwareLength
 *                   = 0x200000 + 2270871 (0x22a697)
 *                   = 0x42a697            <-- 0x42a697 % 4 == 3
 *
 * The staged tokara.trx is 2 270 871 bytes, which is not a multiple of four,
 * so the region between the image and the trailer does not START on a word
 * boundary. Upstream gets away with the same arithmetic because memset_io()
 * is byte-granular (pcie.c:2098-2099); TcmZero() was written as a 32-bit
 * store loop from a base it never checked. The BAR0 backplane writers were
 * never implicated: every one of them is `EROM-enumerated base + a 4-aligned
 * constant`, and 0.11.0.0 exercised all of them on this same machine.
 *
 * THE FIX IS IN TWO LAYERS. The bulk helpers below became alignment-correct
 * (byte prologue, word body, byte epilogue -- memcpy_toio/memset_io
 * semantics), and every narrow accessor now REFUSES a misaligned address with
 * STATUS_DATATYPE_MISALIGNMENT instead of issuing the store. These raw
 * helpers are the last line: they must never be the thing that faults, so
 * they check too and drop the access rather than take the machine down. A
 * refusal costs a code-10 devnode; an unaligned Device-memory store costs the
 * whole machine.
 */
#define HW_ACCESS_ALIGNED(_base, _offset, _width)                              \
    ((((ULONG_PTR)(_base) + (ULONG_PTR)(_offset)) & ((_width) - 1u)) == 0)

/*
 * THE BAR ACCESS GATE (0.149.0.0).
 *
 * MEASURED on the J514s: about 200 s into a boot, a PASSIVE_LEVEL read in
 * TcmBackplaneCopyOut -> HwRead32 took a synchronous external abort (ESR
 * 0x92000410, DFSC 0x10) and killed the guest. KMDF takes a device out of D0
 * as D0Exit -> Dx IRP (pci.sys: D3hot) -> ReleaseHardware; in D3hot a BAR
 * read is an Unsupported Request, and this root complex turns that into an
 * abort, not a 0xffffffff. Before 0.149 the driver had no D0Exit, so nothing
 * stopped the poll timer, a WDI work item's IOCTL wait or the release-time
 * quiesce from reading a BAR the function no longer decoded.
 *
 * EvtDeviceD0Exit now drains every runtime holder of HwRundown, runs the
 * firmware quiesce while the function is still in D0, and closes this gate.
 * The checks here are the backstop under that: the TCM, window and PCIe2
 * choke points refuse with a clean FALSE/STATUS, and the raw helpers below
 * refuse too, like a misaligned access, so a path nobody routed through the
 * choke points still cannot be the thing that faults.
 */
static BOOLEAN
HwBarGateOpen(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    if (ReadAcquire(&Context->HwBarGateClosed) == 0)
        return TRUE;
    if (InterlockedIncrement(&Context->HwBarGateRefusals) == 1) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "BAR gate closed: refusing a BAR0/BAR2 access after "
               "EvtDeviceD0Exit (the function is leaving or has left D0; a "
               "read would be an external abort). Further refusals are "
               "counted in hw_gate_refusals, not logged\n");
    }
    return FALSE;
}

static ULONG
HwRead32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, PUCHAR Base, ULONG Offset)
{
    if (!HwBarGateOpen(Context))
        return 0xffffffffu;
    if (!HW_ACCESS_ALIGNED(Base, Offset, 4u)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "REFUSING a misaligned 32-bit MMIO read at +0x%08lx: on ARM64 "
               "a BAR is Device memory and this would bugcheck the machine "
               "with STATUS_DATATYPE_MISALIGNMENT. Returning all-ones; the "
               "caller's own alignment gate should have caught this first\n",
               Offset);
        return 0xffffffffu;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Offset));
}

static VOID
HwWrite32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, PUCHAR Base, ULONG Offset,
          ULONG Value)
{
    if (!HwBarGateOpen(Context))
        return;
    if (!HW_ACCESS_ALIGNED(Base, Offset, 4u)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "REFUSING a misaligned 32-bit MMIO write of 0x%08lx at "
               "+0x%08lx: this is the exact store that bugchecked 0.12.0.0 "
               "(0x7E / STATUS_DATATYPE_MISALIGNMENT). No store issued\n",
               Value, Offset);
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Offset), Value);
}

/* Same backstop at 2-byte width. The OTP shadow reader is the only 16-bit
 * user and it steps by two from a base it now checks, but "only user today"
 * is not a property the compiler enforces. */
static USHORT
HwRead16(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, PUCHAR Base, ULONG Offset)
{
    if (!HwBarGateOpen(Context))
        return 0xffffu;
    if (!HW_ACCESS_ALIGNED(Base, Offset, 2u)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "REFUSING a misaligned 16-bit MMIO read at +0x%08lx\n", Offset);
        return 0xffffu;
    }
    return READ_REGISTER_USHORT((volatile USHORT *)(Base + Offset));
}

static VOID
HwWrite16(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, PUCHAR Base, ULONG Offset,
          USHORT Value)
{
    if (!HwBarGateOpen(Context))
        return;
    if (!HW_ACCESS_ALIGNED(Base, Offset, 2u)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "REFUSING a misaligned 16-bit MMIO write at +0x%08lx\n",
               Offset);
        return;
    }
    WRITE_REGISTER_USHORT((volatile USHORT *)(Base + Offset), Value);
}

/* Defined much further down; forward-declared here so BOTH choke points --
 * the BAR2 one immediately below and the BAR0 windowed one -- can name their
 * own refusal in start telemetry without either being reordered. */
static VOID
AppleBcmWifiSetBackplaneDetail(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               enum apple_bcm_wifi_backplane_detail Detail);

/* The service Parameters reader. Declared here because AppleBcmWifiHwIdentify
 * reads the sizing-quirk breadcrumb before any MMIO, and it sits well above
 * the definition. */
static ULONG
AppleBcmWifiHwReadParameterUlong(PCWSTR Name, ULONG Default);

/* The cross-restart breadcrumb writer. Declared here because HwIdentify
 * CLEARS the sizing-quirk breadcrumb on success -- which is the only moment
 * the receipt is earned -- and it sits far above the definition. */
static VOID
AppleBcmWifiHwWriteParameterUlong(PCWSTR Name, ULONG Value);

/* The one place a BAR0 address is formed. Declared here because the TCM
 * accessors below are the choke point for BOTH routes and the backplane route
 * is nothing but a call to this, and it sits several hundred lines lower. */
static NTSTATUS
AppleBcmWifiWindowedPrepare(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            ULONG BackplaneAddress, ULONG Length,
                            ULONG AccessWidth, PULONG PageOffset);

/*
 * TCM (BAR2) accessors.
 *
 * EVERY ONE of them goes through TcmInRange(), and TcmInRange() is nothing
 * but a call to the pure planner AppleBcmWifiPlanTcmAccess() plus the
 * telemetry stamp. There is deliberately no second path: the one BAR2 access
 * in this driver that did not answer to a planner is the one that froze the
 * guest on 2026-07-31, and the fix is worth nothing if a later call site can
 * quietly reach Context->Bar2 without asking.
 *
 * The planner's rules and the measured fault that motivates them are in
 * AppleBcmWifiCore.c. The short version: fitting inside the granted aperture
 * is NECESSARY AND NOT SUFFICIENT, because the endpoint claims every address
 * inside a BAR it decodes and answers what it does not back with an
 * Unsupported Request -- a trapped external abort here, not a 0xffffffff.
 *
 * SO THERE ARE TWO GATES, AND THE PLANNER IS ONLY THE FIRST (0.24.0.0). The
 * planner decides everything decidable by arithmetic against the length
 * Windows granted. The second gate, immediately after it, is the one the
 * arithmetic cannot reach: has anything that CANNOT FAULT shown that the
 * endpoint actually decodes this address? Only the posted-write probe can
 * answer yes, it is default-OFF, and so the shipped default is that no TCM
 * access reaches the silicon at all. That is the intended behaviour, not a
 * degraded mode: a refusal costs a code-10 devnode, and the read this gate
 * prevents costs the machine.
 */

/*
 * Record the FIRST refusal and count the rest. Called from the one choke
 * point, so "which call site wanted what" survives into the registry record
 * without a kernel debugger. Verdict 0xffffffff means the decode gate below
 * refused rather than the planner.
 */
static VOID
AppleBcmWifiNoteTcmRefusal(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                           uint32_t Verdict, ULONG Offset, ULONG Length)
{
    if (Context->StartTelemetry.tcm_refusal_count == 0) {
        Context->StartTelemetry.tcm_refusal_verdict = Verdict;
        Context->StartTelemetry.tcm_refusal_offset = (uint32_t)Offset;
        Context->StartTelemetry.tcm_refusal_length = (uint32_t)Length;
    }
    Context->StartTelemetry.tcm_refusal_count++;
}

static BOOLEAN
TcmInRange(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset, ULONG Length)
{
    struct apple_bcm_wifi_tcm_bounds bounds;
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_UNMAPPED;

    /* The BAR gate first: with it closed the function is out of D0 (or about
     * to be), so no TCM route -- BAR2 direct or the BAR0 backplane window --
     * may issue anything. Not a TCM refusal, so not counted as one. */
    if (!HwBarGateOpen(Context))
        return FALSE;
    if (Context->Bar2 == NULL) {
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_TCM_UNMAPPED);
        AppleBcmWifiNoteTcmRefusal(Context,
                                   (uint32_t)APPLE_BCM_WIFI_TCM_UNMAPPED,
                                   Offset, Length);
        return FALSE;
    }

    bounds.bar2_length = (uint32_t)Context->Bar2Length;
    bounds.ram_base = Context->Hardware.RamBase;
    bounds.ram_size = Context->Hardware.RamSize;
    bounds.window_proven = Context->Hardware.TcmWindowProven ? 1 : 0;

    if (AppleBcmWifiPlanTcmAccess(&bounds, (uint32_t)Offset, (uint32_t)Length,
                                  &verdict)) {
        /*
         * ==================================================================
         * THE SECOND GATE: "IT FITS" IS NOT PERMISSION.
         * ==================================================================
         *
         * Everything the planner just checked is arithmetic against the
         * length the PnP arbiter GRANTED. This driver's own measurements say
         * that is necessary and not sufficient, and the gap is not
         * hypothetical -- it is this unit:
         *
         *   granted BAR2 length          16 MB
         *   aperture that actually decodes [0, 0x1fffff]  (2 MB)
         *   RamBase                       0x200000        <-- the cliff
         *
         * So every legal-by-arithmetic offset in the entire RAM window is an
         * address the endpoint answers with an Unsupported Request. A WRITE
         * there is swallowed in silence (that is how 2 270 871 bytes
         * vanished); a READ there is a synchronous external abort, which in a
         * driver thread is a bugcheck and a chkdsk.
         *
         * Therefore: no access reaches Context->Bar2 until something has
         * shown the endpoint claims the address.
         *
         * THERE IS NO EXEMPTION ANY MORE (0.25.0.0). Up to 0.24.0.0 the
         * posted-write probe was allowed through this gate on the grounds
         * that a posted write cannot fault. It cannot -- and on 2026-08-01 it
         * HUNG THE MACHINE instead, because "cannot fault" is a claim about
         * error reporting and not about forward progress. The exemption and
         * the probe are both gone; see APPLE_BCM_WIFI_REG_APERTURE_PROBE in
         * AppleBcmWifiHardware.h.
         *
         * So nothing in this driver can set TcmDecodeProven, and this gate is
         * therefore TOTAL: every BAR2 access, read or write, above or below
         * RamBase, is refused. That is not a degraded mode awaiting a knob --
         * it is the shipped contract until the aperture is established from
         * outside Windows, where a wedge costs a chainload instead of a boot.
         */
        if (Context->Hardware.TcmDecodeProven)
            return TRUE;

        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_DECODE_UNPROVEN);
        AppleBcmWifiNoteTcmRefusal(Context, 0xffffffffu, Offset, Length);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "refusing a TCM access at TCM+0x%08lx+0x%lx: it fits inside "
               "the 0x%lx-byte BAR2 the arbiter granted and inside the RAM "
               "window, and NOTHING HAS PROVEN the endpoint decodes it. "
               "MEASURED on this part: BAR2 decodes [0,0x1fffff] and dies at "
               "0x%08lx, which is exactly RamBase -- so a read here is an "
               "external abort and a bugcheck. Enable %ws to let the "
               "posted-write probe establish the proof\n",
               Offset, Length, Context->Bar2Length,
               Context->Hardware.RamBase, APPLE_BCM_WIFI_REG_APERTURE_PROBE);
        return FALSE;
    }

    AppleBcmWifiNoteTcmRefusal(Context, (uint32_t)verdict, Offset, Length);

    /*
     * A refused access is a named refusal, not a silent FALSE: the whole
     * point is that the next boot can say WHICH gate stopped it without a
     * kernel debugger. The mapping is one-for-one and total, so a verdict
     * this switch does not know about would be a new planner rule that forgot
     * its telemetry code -- report it as unproven rather than as OK.
     */
    switch (verdict) {
    case APPLE_BCM_WIFI_TCM_BAD_LENGTH:
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_BAD_LENGTH);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "refusing a TCM access of 0x%lx bytes at TCM+0x%08lx: the "
               "length is zero or exceeds the whole 0x%lx-byte BAR2\n",
               Length, Offset, Context->Bar2Length);
        break;
    case APPLE_BCM_WIFI_TCM_OUT_OF_APERTURE:
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_OUT_OF_APERTURE);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "refusing a TCM access at TCM+0x%08lx+0x%lx: it runs past the "
               "0x%lx-byte BAR2 the PnP arbiter granted (translated resource "
               "list, not a constant)\n",
               Offset, Length, Context->Bar2Length);
        break;
    case APPLE_BCM_WIFI_TCM_OUT_OF_RAM_WINDOW:
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_OUT_OF_RAM_WINDOW);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "refusing a TCM access at TCM+0x%08lx+0x%lx: inside BAR2 but "
               "outside the RAM window [0x%08lx,0x%08lx) the memory core "
               "reports it backs\n",
               Offset, Length, Context->Hardware.RamBase,
               Context->Hardware.RamBase + Context->Hardware.RamSize);
        break;
    case APPLE_BCM_WIFI_TCM_UNMAPPED:
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_TCM_UNMAPPED);
        break;
    case APPLE_BCM_WIFI_TCM_WINDOW_UNPROVEN:
    case APPLE_BCM_WIFI_TCM_OK:
    default:
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_WINDOW_UNPROVEN);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "refusing a TCM access at TCM+0x%08lx+0x%lx: the RAM window has "
               "not been derived from the memory core and proven yet. This is "
               "the gate that the 2026-07-31 guest freeze went through: an "
               "offset inside the aperture is not an offset the silicon "
               "backs\n",
               Offset, Length);
        break;
    }
    return FALSE;
}

/*
 * THE DOWNLOAD-ENTRY LADDER RUNG STAMP (0.66.0.0).
 *
 * MEASURED 2026-08-06, 0.65, gens 93 and 172: the last publish of both
 * stalled starts was the DOWNLOAD_ENTRY flush at the end of the download
 * preamble (AppleBcmWifiHwDownloadFirmware, after the re-edge), and the next
 * possible publish -- download_step IMAGE_COPIED -- never came. Everything
 * between the two, which is the two-ended gate and the whole 2.27 MB
 * windowed copy, executed invisibly or not at all: the gate stamps
 * tcm_backplane_gate_state in MEMORY, and a record is a snapshot at publish
 * time, so those stamps do not exist to a reader. gate_state 0 in the gen
 * 172 record was read as "the gate never ran"; it only ever meant "nothing
 * published after the preamble flush". This ladder ends that ambiguity the
 * same way datapath_step ended it for StartDatapath.
 *
 * Flush is the CALLER's choice, per the fabric asymmetry (see the sweep
 * doctrine below and the v43 note in AppleBcmWifiTelemetry.h): a rung whose
 * next device access is a READ flushes, because an unanswered read is a
 * synchronous external abort that can take the guest with it; a rung whose
 * next access is only posted WRITES does not, because an unanswered write
 * wedges the issuing CPU while the rest of the guest -- and the registry
 * assign this publish already made -- survives to be read over SSH.
 *
 * Registry I/O, so PASSIVE only; AppleBcmWifiHwPublishTelemetryAtSite()
 * checks and refuses rather than bugchecking. Every caller today is the
 * download work item, which is PASSIVE by construction.
 */
static VOID
AppleBcmWifiHwMarkDownloadEntryStep(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                    uint32_t Step, BOOLEAN Flush)
{
    Context->StartTelemetry.download_entry_step = Step;
    AppleBcmWifiHwPublishTelemetryAtSite(
        Context, APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_ENTRY_STEP, Flush);
}

/*
 * ==========================================================================
 * THE SECOND ROUTE: TCM THROUGH THE BAR0 BACKPLANE WINDOW. (0.27.0.0)
 * ==========================================================================
 *
 * WHY IT IS TWO FUNCTIONS AND NOT TWELVE. Every TCM accessor above has a
 * width -- 8, 16 or 32 bits -- because BAR2 is Device memory and the width of
 * a store is part of the transaction. The backplane route inherits that
 * discipline through ONE pair of copy primitives rather than through a
 * parallel set of width-specific accessors, and that is a deliberate choice
 * with a reason on each side:
 *
 *   - The TCM is MEMORY, not a register block. brcmfmac reaches it with
 *     memcpy_toio()/memcpy_fromio(), which are byte-and-word granular by
 *     construction (pcie.c:1707 for the image, :2094-2099 for the clear), so
 *     splitting a 16-bit access into two byte accesses is what the reference
 *     implementation already does and cannot be wrong here.
 *   - A parallel set of accessors is a second choke point, and this file's
 *     entire history says a second path to the hardware is how the guarded
 *     one gets bypassed. The 2026-07-31 freeze was exactly that.
 *
 * SO: one CopyIn, one CopyOut, both splitting at the 4 KiB window granule,
 * both re-planning every chunk through AppleBcmWifiPlanTcmBackplaneAccess()
 * and AppleBcmWifiWindowedPrepare(). The split arithmetic is never trusted --
 * the planner re-checks each chunk, so a mistake here is a refusal and not an
 * out-of-window access.
 *
 * THE ALIGNMENT PROPERTY THAT MAKES THE THREE-PHASE COPY STILL CORRECT: the
 * page offset the window planner returns is `address & 0xfff`, so it is
 * congruent to the backplane address modulo 4096 and therefore has the SAME
 * low two bits. A prologue that byte-copies until the page offset is
 * 4-aligned aligns the backplane address at the same moment. That is why the
 * loops below can reason about alignment in page-offset space at all.
 */
static BOOLEAN
TcmBackplaneChunk(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                  ULONG Remaining, PULONG PageOffset, PULONG ChunkLength)
{
    uint32_t backplane = 0;
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_UNMAPPED;
    ULONG chunk;

    /*
     * ==================================================================
     * TWO REFUSALS THAT MAKE THIS A DOWNLOAD-TIME ROUTE AND NOTHING ELSE.
     * ==================================================================
     *
     * (1) IRQL. Moving the window is a PCI CONFIG WRITE through
     *     BUS_INTERFACE_STANDARD::SetBusData, and that is PASSIVE_LEVEL only.
     *     A TCM access from a DPC would be an IRQL_NOT_LESS_OR_EQUAL -- the
     *     exact bugcheck 0.24.0.0 took during teardown. Checked rather than
     *     assumed, because "every caller is PASSIVE today" is the kind of
     *     invariant that decays.
     *
     * (2) THE LATCHED WINDOW. AppleBcmWifiHwLatchPcie2Window() parks config
     *     0x80 on the PCIe2 core and the ISR then reads MAILBOXINT as a bare
     *     BAR0 + offset access at device IRQL, with no window manipulation --
     *     that invariant is what makes the ISR legal at all. A TCM access
     *     that moved the window afterwards would leave a DPC or an ISR reading
     *     whatever core the window happened to land on.
     *
     * So the route is available for exactly the phase it was built for: the
     * firmware download, at PASSIVE_LEVEL, before the datapath starts. If the
     * steady-state driver ever needs TCM, it must say so and get its own
     * mechanism -- silently stealing the mailbox window is not a fallback,
     * it is a corruption with no symptom at the point of the mistake.
     */
    if (KeGetCurrentIrql() > PASSIVE_LEVEL ||
        Context->Hardware.Pcie2WindowLatched) {
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_LATCHED_ACCESS_REFUSED);
        AppleBcmWifiNoteTcmRefusal(Context,
                                   (uint32_t)APPLE_BCM_WIFI_TCM_UNMAPPED,
                                   Offset, Remaining);
        return FALSE;
    }

    /* Bytes left in the 4 KiB window this offset lands in. Computed from the
     * BACKPLANE address, because that is what the window register takes. */
    chunk = APPLE_BCM_WIFI_BAR0_WINDOW_GRANULE -
            ((Context->Hardware.TcmBackplaneBase + Offset) &
             (APPLE_BCM_WIFI_BAR0_WINDOW_GRANULE - 1u));
    if (chunk > Remaining)
        chunk = Remaining;

    if (!AppleBcmWifiPlanTcmBackplaneAccess(
            Context->Hardware.TcmBackplaneBase, Context->Hardware.RamBase,
            Context->Hardware.RamSize, (uint32_t)Offset, (uint32_t)chunk,
            &backplane, &verdict)) {
        AppleBcmWifiNoteTcmRefusal(Context, (uint32_t)verdict, Offset, chunk);
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_OUT_OF_RAM_WINDOW);
        return FALSE;
    }
    /* Width 1: a byte access is legal at every address, and the copy loops
     * below widen to 32 bits only once the page offset is 4-aligned. Asking
     * for width 4 here would refuse a legal unaligned chunk start -- and the
     * firmware image is 2 270 871 bytes, so unaligned chunk starts are the
     * normal case, not the exception. */
    if (!NT_SUCCESS(AppleBcmWifiWindowedPrepare(Context, backplane, chunk, 1u,
                                                PageOffset))) {
        AppleBcmWifiNoteTcmRefusal(Context,
                                   (uint32_t)APPLE_BCM_WIFI_TCM_UNMAPPED,
                                   Offset, chunk);
        return FALSE;
    }
    Context->StartTelemetry.tcm_backplane_window_moves++;
    *ChunkLength = chunk;
    return TRUE;
}

/*
 * Copy-progress milestones (0.66.0.0). NOT ABI -- the interval is a driver
 * choice; the rung value and the cumulative byte counter are what a reader
 * uses. 256 KiB across a 2 270 871-byte image is nine publishes, each a
 * registry assign with no flush: a stalled copy and a merely slow copy have
 * been indistinguishable in the record ("never returns" was concluded from
 * a read taken ~seconds after restart), and two reads of the live registry a
 * minute apart settle it -- bytes advancing is a slow copy, bytes frozen is
 * a wedge, and the last milestone brackets the wedged page to 64 granules.
 * The 64 KiB floor keeps the 4-byte accessors and small copies publish-free.
 */
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_PROGRESS_BYTES 0x40000u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_PROGRESS_FLOOR 0x10000u

static BOOLEAN
TcmBackplaneCopyIn(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                   const UCHAR *Source, ULONG Length)
{
    ULONG done = 0;
    ULONG milestone = APPLE_BCM_WIFI_DOWNLOAD_ENTRY_PROGRESS_BYTES;

    while (done < Length) {
        ULONG page = 0;
        ULONG chunk = 0;
        ULONG index;

        if (!TcmBackplaneChunk(Context, Offset + done, Length - done, &page,
                               &chunk))
            return FALSE;
        for (index = 0; index < chunk && ((page + index) & 3u) != 0; index++)
            WRITE_REGISTER_UCHAR(Context->Bar0 + page + index,
                                 Source[done + index]);
        for (; index + 4 <= chunk; index += 4) {
            ULONG word = (ULONG)Source[done + index] |
                         ((ULONG)Source[done + index + 1] << 8) |
                         ((ULONG)Source[done + index + 2] << 16) |
                         ((ULONG)Source[done + index + 3] << 24);

            HwWrite32(Context, Context->Bar0, page + index, word);
        }
        for (; index < chunk; index++)
            WRITE_REGISTER_UCHAR(Context->Bar0 + page + index,
                                 Source[done + index]);
        done += chunk;
        Context->StartTelemetry.tcm_backplane_bytes_written += chunk;
        if (Length >= APPLE_BCM_WIFI_DOWNLOAD_ENTRY_PROGRESS_FLOOR &&
            done >= milestone && done < Length) {
            AppleBcmWifiHwMarkDownloadEntryStep(
                Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_COPY_PROGRESS, FALSE);
            while (milestone <= done)
                milestone += APPLE_BCM_WIFI_DOWNLOAD_ENTRY_PROGRESS_BYTES;
        }
    }
    return TRUE;
}

/*
 * ==========================================================================
 * THE SECOND GATE FOR THE BACKPLANE TCM ROUTE. (0.64.0.0)
 * ==========================================================================
 *
 * MEASURED 2026-08-06, 0.61 and 0.63, cold boot, GUEST LOST both times --
 * disassembled from the shipped binary, not inferred:
 *
 *   ELR = module + 0x12118  -> HwRead32's volatile load
 *   x30 = module + 0x1DA7C  -> the HwRead32(Context->Bar0, page + index) in
 *                              TcmBackplaneCopyOut() below
 *   x1  = page + index = 0    ESR 0x92000010 EC 0x24, FAR = BAR0 + 0
 *
 * An ordinary windowed TCM read, at a backplane address whose page offset
 * computed to zero, of SRAM the endpoint does not back.
 *
 * TcmBackplaneChunk() runs the planner and refuses on IRQL and on the latched
 * window. That is the FIRST gate -- everything decidable by arithmetic. This
 * file's own doctrine, in the comment above the TCM accessors, says the
 * arithmetic is necessary and not sufficient and that a second gate must ask
 * whether anything THAT CANNOT FAULT has shown the endpoint decodes the
 * address. BAR2 has that gate. The backplane route never did, so it reached
 * the same unbacked SRAM through a different aperture and RELOCATED the abort
 * instead of avoiding it.
 *
 * THE PROOF, WITH NO FAULTING STEP.
 *   - A PCIe memory WRITE is posted: no completion, so no abort at the CPU.
 *   - A READ is non-posted: an Unsupported Request becomes an external abort.
 *   - PCI config space is root-complex terminated: reading it cannot abort
 *     whatever the endpoint is doing.
 * So: clear the Status error bits, issue a POSTED write, and read config
 * space back. If the endpoint refused the write, the root complex latched it
 * and we learn that without ever issuing a read that could kill the machine.
 *
 * THE W1C IS READ BACK, and so is the probe. A write returning success does
 * not mean the register accepted it -- measured freshly on USB4 the same day,
 * where a config write returned success and the register silently held its
 * original value. Neither half of this gate trusts a write.
 *
 * WHERE IT PROBES. RamBase + RamSize - 4, the shared-info word: the driver
 * already zeroes it deliberately during download, so writing it is
 * non-destructive by design, and it is the one word in TCM this driver owns
 * outright. Taken ONCE and cached -- after the firmware publishes, that word
 * carries the shared-info pointer and must never be clobbered.
 *
 * READS ONLY. Posted writes cannot abort, so the image copy-in is untouched;
 * it is the copy-OUT that faulted and the copy-OUT that refuses. Every caller
 * already handles FALSE: the post-release sampler skips the slot, the
 * read-back verifier reports a mismatch. Failing closed costs a code-10
 * devnode. Not failing closed costs the machine and a six-minute recovery.
 */
/*
 * ONE END OF THE PROBE. Runs the full no-faulting-step sequence against a
 * single address and reports whether the endpoint backs it. High selects the
 * upper slot so each end records its own address, status and read-back --
 * a proof that does not say WHERE it proved is the phantom this gate exists
 * to avoid.
 */
static BOOLEAN
TcmBackplaneProbeOneEnd(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                        ULONG probeAddress, BOOLEAN High)
{
    ULONG statusPre = 0;
    ULONG statusPost = 0;
    ULONG confirm = 0;
    ULONG readback = 0;
    ULONG page = 0;
    ULONG chunk = 0;
    const ULONG probeValue = 0u;

    if (High)
        Context->StartTelemetry.tcm_backplane_gate_address_hi =
            (uint32_t)probeAddress;
    else
        Context->StartTelemetry.tcm_backplane_gate_address =
            (uint32_t)probeAddress;
    Context->StartTelemetry.tcm_backplane_gate_written = (uint32_t)probeValue;
    Context->StartTelemetry.tcm_backplane_gate_sampled |=
        High ? APPLE_BCM_WIFI_TCM_GATE_SAMPLED_TARGET_HI
             : APPLE_BCM_WIFI_TCM_GATE_SAMPLED_TARGET;

    /* 1. Config space cannot fault. */
    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &statusPre)))
        return FALSE;
    Context->StartTelemetry.tcm_backplane_gate_status_pre = (uint32_t)statusPre;
    Context->StartTelemetry.tcm_backplane_gate_sampled |=
        APPLE_BCM_WIFI_TCM_GATE_SAMPLED_STATUS_PRE;
    Context->StartTelemetry.tcm_backplane_gate_state |=
        APPLE_BCM_WIFI_TCM_GATE_STATUS_PRE_READ;

    /* 2. W1C the error bits, then READ BACK to prove the write took. */
    (VOID)AppleBcmWifiConfigWrite32(
        Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS,
        statusPre | APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK);
    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &confirm)))
        return FALSE;
    if ((confirm & APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK) != 0u) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "backplane TCM gate: Status error bits did not clear "
               "(0x%08lx -> 0x%08lx). Refusing every backplane TCM READ: "
               "without a clean baseline the probe below cannot be read as a "
               "verdict\n",
               statusPre, confirm);
        return FALSE;
    }
    Context->StartTelemetry.tcm_backplane_gate_state |=
        APPLE_BCM_WIFI_TCM_GATE_ERRORS_CLEARED;

    /* 3. The POSTED write. This is the step that cannot abort at the CPU. */
    if (!TcmBackplaneChunk(Context, probeAddress, (ULONG)sizeof(ULONG), &page,
                           &chunk) ||
        chunk < sizeof(ULONG))
        return FALSE;
    /* Rung + the exact page offset the probe will touch, published BEFORE
     * the write goes out. No flush: the write is posted, and the wedge it
     * can cause stops this CPU while the registry assign survives. A stall
     * between this rung and *_ARMED is the posted write (or its post-status
     * config read) never completing. */
    Context->StartTelemetry.download_entry_gate_page = (uint32_t)page;
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context,
        High ? APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_HIGH_WINDOWED
             : APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_WINDOWED,
        FALSE);
    HwWrite32(Context, Context->Bar0, page, probeValue);
    Context->StartTelemetry.tcm_backplane_gate_state |=
        APPLE_BCM_WIFI_TCM_GATE_PROBE_WRITTEN;

    /* 4. Did the root complex latch a refusal? Config space, so safe. */
    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &statusPost)))
        return FALSE;
    if (High) {
        Context->StartTelemetry.tcm_backplane_gate_status_post_hi =
            (uint32_t)statusPost;
        Context->StartTelemetry.tcm_backplane_gate_sampled |=
            APPLE_BCM_WIFI_TCM_GATE_SAMPLED_STATUS_POST_HI;
    } else {
        Context->StartTelemetry.tcm_backplane_gate_status_post =
            (uint32_t)statusPost;
        Context->StartTelemetry.tcm_backplane_gate_sampled |=
            APPLE_BCM_WIFI_TCM_GATE_SAMPLED_STATUS_POST;
    }
    Context->StartTelemetry.tcm_backplane_gate_state |=
        APPLE_BCM_WIFI_TCM_GATE_STATUS_POST_READ;

    if ((statusPost & APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK) != 0u) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "backplane TCM gate: the endpoint REFUSED a posted write to "
               "TCM+0x%08lx (Status 0x%08lx). The window decodes arithmetically "
               "and the device does not back it -- exactly the state that "
               "aborts a read and takes the guest down. Refusing every "
               "backplane TCM READ this start\n",
               probeAddress, statusPost);
        return FALSE;
    }
    Context->StartTelemetry.tcm_backplane_gate_state |=
        APPLE_BCM_WIFI_TCM_GATE_NO_ABORT;

    /* Rung, FLUSHED: the very next device access is the read-back below,
     * and an unanswered READ on this fabric is a synchronous external abort
     * that can take the guest down -- one such capture already exists for
     * this exact load (ESR ISS 0x10, x1 = 0). If that happens, this flush is
     * the record that names it; if the read instead wedges this CPU, the
     * assign alone would have been enough. Note the side effect either way:
     * this publish inserts registry-I/O time between the posted write and
     * the read-back, so if 0.66's gate passes where 0.65 stalled, suspect
     * the added delay before crediting anything else. */
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context,
        High ? APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_HIGH_ARMED
             : APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_ARMED,
        TRUE);

    /*
     * 5. ONLY NOW is a read safe, and it is the second half of the
     * write-does-not-mean-accepted rule: the posted write drew no abort, so
     * read it back and prove the location holds what we put there.
     */
    readback = HwRead32(Context, Context->Bar0, page);
    if (High) {
        Context->StartTelemetry.tcm_backplane_gate_readback_hi =
            (uint32_t)readback;
        Context->StartTelemetry.tcm_backplane_gate_sampled |=
            APPLE_BCM_WIFI_TCM_GATE_SAMPLED_READBACK_HI;
    } else {
        Context->StartTelemetry.tcm_backplane_gate_readback =
            (uint32_t)readback;
        Context->StartTelemetry.tcm_backplane_gate_sampled |=
            APPLE_BCM_WIFI_TCM_GATE_SAMPLED_READBACK;
    }
    Context->StartTelemetry.tcm_backplane_gate_state |=
        APPLE_BCM_WIFI_TCM_GATE_READBACK_TAKEN;
    if (readback != probeValue) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "backplane TCM gate: TCM+0x%08lx accepted a posted write with "
               "no abort and read back 0x%08lx instead of 0x%08lx. The "
               "aperture answers and does not store; refusing every backplane "
               "TCM READ\n",
               probeAddress, readback, probeValue);
        return FALSE;
    }
    Context->StartTelemetry.tcm_backplane_gate_state |=
        APPLE_BCM_WIFI_TCM_GATE_READBACK_MATCHED |
        (High ? APPLE_BCM_WIFI_TCM_GATE_HIGH_PROVEN
              : APPLE_BCM_WIFI_TCM_GATE_LOW_PROVEN);
    HW_LOG(DPFLTR_INFO_LEVEL,
           "backplane TCM gate: %s end at TCM+0x%08lx backs a posted write "
           "and reads it back exactly\n",
           High ? "high" : "low", probeAddress);
    return TRUE;
}

/*
 * BOTH ENDS, AND PROVEN ONLY WITH BOTH.
 *
 * MEASURED 2026-08-06 in m1n1 (0.41): the aperture is live from RamBase
 * upward and DEAD BELOW IT even when fully open. The endpoint backs some
 * addresses and not others, so one probe cannot license a range. Two captures
 * of the bugcheck said the same thing from the other side -- x1 = 0 on one,
 * x1 = 0xffc on another, same caller, same abort. The aborting thing is a
 * RANGE, so the proof has to be one too.
 *
 * Called at download entry, BEFORE the image copy, where both ends are
 * don't-care and a posted write to RamBase cannot corrupt an entry vector
 * that has not been written yet. The lazy call from TcmBackplaneCopyOut
 * survives as a backstop for any read that somehow precedes the download.
 */
static BOOLEAN
TcmBackplaneProveDecode(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;

    if ((Context->StartTelemetry.tcm_backplane_gate_state &
         APPLE_BCM_WIFI_TCM_GATE_PROVEN) != 0u)
        return TRUE;
    /* One attempt per start. A probe that failed once will fail again, and
     * re-probing on every read would turn a refusal into a storm of writes. */
    if ((Context->StartTelemetry.tcm_backplane_gate_state &
         APPLE_BCM_WIFI_TCM_GATE_ATTEMPTED) != 0u)
        return FALSE;
    Context->StartTelemetry.tcm_backplane_gate_state |=
        APPLE_BCM_WIFI_TCM_GATE_ATTEMPTED;

    if (hw->RamSize < sizeof(ULONG))
        return FALSE;

    /* Low end first: it is the one the m1n1 trace says is the boundary, so a
     * range that is going to fail is likeliest to fail here and say so before
     * the high end is even attempted. The *_DONE rung is stamped on BOTH
     * verdicts -- it marks that the probe RETURNED, and the verdict itself is
     * in tcm_backplane_gate_state, which this publish carries. */
    {
        BOOLEAN endOk = TcmBackplaneProbeOneEnd(Context, hw->RamBase, FALSE);

        AppleBcmWifiHwMarkDownloadEntryStep(
            Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_DONE, FALSE);
        if (!endOk)
            return FALSE;
        endOk = TcmBackplaneProbeOneEnd(
            Context, hw->RamBase + hw->RamSize - (ULONG)sizeof(ULONG), TRUE);
        AppleBcmWifiHwMarkDownloadEntryStep(
            Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_HIGH_DONE, FALSE);
        if (!endOk)
            return FALSE;
    }

    Context->StartTelemetry.tcm_backplane_gate_state |=
        APPLE_BCM_WIFI_TCM_GATE_PROVEN;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "backplane TCM gate PROVEN across TCM+0x%08lx..0x%08lx: both ends "
           "back a posted write with no abort latched. Backplane TCM reads "
           "are licensed this start\n",
           hw->RamBase, hw->RamBase + hw->RamSize - (ULONG)sizeof(ULONG));
    return TRUE;
}

static BOOLEAN
TcmBackplaneCopyOut(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                    UCHAR *Dest, ULONG Length)
{
    ULONG done = 0;

    if (!TcmBackplaneProveDecode(Context)) {
        Context->StartTelemetry.tcm_backplane_gate_state |=
            APPLE_BCM_WIFI_TCM_GATE_REFUSED;
        Context->StartTelemetry.tcm_backplane_gate_refusals++;
        return FALSE;
    }

    while (done < Length) {
        ULONG page = 0;
        ULONG chunk = 0;
        ULONG index;

        if (!TcmBackplaneChunk(Context, Offset + done, Length - done, &page,
                               &chunk))
            return FALSE;
        for (index = 0; index < chunk && ((page + index) & 3u) != 0; index++)
            Dest[done + index] = READ_REGISTER_UCHAR(Context->Bar0 + page +
                                                     index);
        for (; index + 4 <= chunk; index += 4) {
            ULONG word = HwRead32(Context, Context->Bar0, page + index);

            Dest[done + index] = (UCHAR)(word & 0xffu);
            Dest[done + index + 1] = (UCHAR)((word >> 8) & 0xffu);
            Dest[done + index + 2] = (UCHAR)((word >> 16) & 0xffu);
            Dest[done + index + 3] = (UCHAR)((word >> 24) & 0xffu);
        }
        for (; index < chunk; index++)
            Dest[done + index] = READ_REGISTER_UCHAR(Context->Bar0 + page +
                                                     index);
        done += chunk;
    }
    return TRUE;
}

/*
 * ==========================================================================
 * THE DIRECT BAR2 BULK DOWNLOAD. WRITES ONLY. (0.72.0.0)
 * ==========================================================================
 *
 * THE STALL THIS REMOVES. The whole TCM population -- the 2 270 871-byte
 * image, the signed trailer and the ~700 KiB clear -- has gone out through
 * the 4 KiB BAR0 backplane window: one config-space window move (a KMDF
 * SetBusData + read-back round trip) per 4 KiB page, and one
 * WRITE_REGISTER_ULONG -- each with its own barrier -- per 32-bit word.
 * That is ~750k serialized uncached stores plus ~750 window moves, inside
 * the PnP start path, and it takes MANY SECONDS. The reference does the
 * same copy as one memcpy_toio() over the ioremapped BAR2 at rambase
 * (pcie.c:2064-2065) and is done in milliseconds.
 *
 * WHY A BULK BAR2 WRITE IS SAFE WHERE A BAR2 READ IS NOT. A PCIe memory
 * WRITE is POSTED: there is no completion, so an unbacked or undecoded
 * target cannot abort the CPU -- the worst case is a dropped write and a
 * latched PCI Status error. Only a READ (non-posted) can come back as the
 * synchronous external abort that has taken this machine down. So the copy
 * needs no read license; it needs BOUNDS, and it gets exactly the ones
 * every other TCM access answers to: the pure planner
 * AppleBcmWifiPlanTcmAccess() re-checked per access (fits the granted BAR2
 * length, inside [RamBase, RamBase + RamSize), window proven).
 *
 * WHAT "CANNOT FAULT" DOES NOT COVER, AND HOW IT IS ANSWERED. 2026-08-01
 * (see the 0.25.0.0 note above AppleBcmWifiHwProbeTcmAperture): two posted
 * writes into a COLD aperture wedged the machine -- no fault, no forward
 * progress either. That state is exactly what the arming ladder excludes:
 * the route arms only when (1) the sys_mem reset->up edge completed this
 * boot -- the measured event that makes BAR2 decode on this part at all
 * (and what 0.68's SSRESET path boots firmware through), (2) the two-ended
 * posted-write gate has PROVEN both ends of the RAM window store data, and
 * (3) TcmDirectProveBar2Decode() below has pushed ONE posted word through
 * BAR2 itself, checked PCI Status through config space (root-complex
 * terminated -- cannot fault, cannot wedge), and read the word back through
 * the ALREADY-LICENSED backplane window. Both apertures reach the same
 * SRAM (measured 2026-08-06 in m1n1, both directions), so that round trip
 * proves BAR2 decode and storage with no faultable step anywhere.
 *
 * READS ARE UNTOUCHED. Every copy-out -- the image read-back verification,
 * the shared-word poll, the console dump -- keeps the two-ended decode gate
 * exactly as it was. This block adds no read of any kind.
 *
 * NOT A SILENT FALLBACK. The route is decided ONCE, at download entry, from
 * the receipts above; download_route and download_route_detail publish the
 * decision and every reason bit, and a per-access planner refusal that
 * drops one write back to the windowed path is receipted too
 * (PLAN_REFUSED_FALLBACK). The failure modes stay distinguishable in the
 * record, which is the objection the no-fallback doctrine exists to serve.
 */
static BOOLEAN
TcmDirectWritePlanned(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                      ULONG Length)
{
    struct apple_bcm_wifi_tcm_bounds bounds;
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_UNMAPPED;

    if (Context->Bar2 == NULL || !HwBarGateOpen(Context))
        return FALSE;
    bounds.bar2_length = (uint32_t)Context->Bar2Length;
    bounds.ram_base = Context->Hardware.RamBase;
    bounds.ram_size = Context->Hardware.RamSize;
    bounds.window_proven = Context->Hardware.TcmWindowProven ? 1 : 0;
    return AppleBcmWifiPlanTcmAccess(&bounds, (uint32_t)Offset,
                                     (uint32_t)Length, &verdict)
               ? TRUE
               : FALSE;
}

/*
 * The bulk posted-write copy: byte prologue to 4-alignment, 32-bit word
 * body, byte epilogue -- the exact three-phase shape TcmCopyIn() has always
 * used (and memcpy_toio's own discipline), because BAR2 is Device memory
 * and a misaligned 32-bit store there is the 0.12.0.0 bugcheck.
 *
 * Plain volatile stores, ONE KeMemoryBarrier() at the end. Device-nGnRE
 * keeps stores to the same peripheral in order, so the per-store barrier
 * WRITE_REGISTER_ULONG inserts buys nothing inside the loop; the single
 * trailing barrier orders the last store ahead of whatever MMIO (the CA7
 * release) follows. This is where the ~750k barriers go away.
 *
 * The word loop's cast is aligned by construction: Bar2 is a page-aligned
 * MmMapIoSpace mapping, and the loop only enters it once (Offset + index)
 * is 4-aligned.
 */
static BOOLEAN
TcmDirectBulkCopyIn(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                    const UCHAR *Source, ULONG Length)
{
    volatile UCHAR *base = (volatile UCHAR *)Context->Bar2;
    ULONG index;

    /* Belt over the caller's own check: the planner is re-run here so no
     * future call site can reach the store loop unplanned. */
    if (!TcmDirectWritePlanned(Context, Offset, Length))
        return FALSE;
    for (index = 0; index < Length && ((Offset + index) & 3u) != 0; index++)
        base[Offset + index] = Source[index];
    for (; index + 4 <= Length; index += 4) {
        ULONG word = (ULONG)Source[index] | ((ULONG)Source[index + 1] << 8) |
                     ((ULONG)Source[index + 2] << 16) |
                     ((ULONG)Source[index + 3] << 24);

        *(volatile ULONG *)(base + Offset + index) = word;
    }
    for (; index < Length; index++)
        base[Offset + index] = Source[index];
    KeMemoryBarrier();
    Context->StartTelemetry.download_direct_bytes += (uint32_t)Length;
    return TRUE;
}

/* memset_io over BAR2, same three-phase shape and the same single trailing
 * barrier. Serves the ~700 KiB step-7 clear without pushing 4 KiB pages of
 * zeros through a byte-buffer loop. */
static BOOLEAN
TcmDirectBulkZero(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                  ULONG Length)
{
    volatile UCHAR *base = (volatile UCHAR *)Context->Bar2;
    ULONG index;

    if (!TcmDirectWritePlanned(Context, Offset, Length))
        return FALSE;
    for (index = 0; index < Length && ((Offset + index) & 3u) != 0; index++)
        base[Offset + index] = 0;
    for (; index + 4 <= Length; index += 4)
        *(volatile ULONG *)(base + Offset + index) = 0;
    for (; index < Length; index++)
        base[Offset + index] = 0;
    KeMemoryBarrier();
    Context->StartTelemetry.download_direct_bytes += (uint32_t)Length;
    return TRUE;
}

/*
 * The per-access decision the dispatchers ask. FALSE is never silent: an
 * armed route whose planner refuses one access stamps
 * PLAN_REFUSED_FALLBACK, so a record showing the direct route with a
 * windowed remainder names why (the expected case is the unsigned reset
 * vector at TCM+0, which sits below RamBase by design and is refused by
 * BOTH routes' planners identically).
 */
static BOOLEAN
TcmDirectWriteAllowed(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                      ULONG Length)
{
    if (!Context->Hardware.TcmDirectWriteArmed)
        return FALSE;
    if (!TcmDirectWritePlanned(Context, Offset, Length)) {
        Context->StartTelemetry.download_route_detail |=
            APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PLAN_REFUSED_FALLBACK;
        return FALSE;
    }
    return TRUE;
}

/*
 * The download write timer. Armed only for the span of
 * AppleBcmWifiHwDownloadFirmware(), so the steady-state accessors never pay
 * for a KeQueryPerformanceCounter pair. Accumulates ticks INSIDE the write
 * primitives rather than wall-clocking the whole download section, so the
 * number is the copy itself -- not the NVRAM strip, the RNG call or the
 * registry publishes interleaved between the copies.
 */
static ULONG64
TcmDownloadMeasureBegin(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    if (!Context->Hardware.DownloadMeasureArmed)
        return 0;
    return (ULONG64)KeQueryPerformanceCounter(NULL).QuadPart;
}

static VOID
TcmDownloadMeasureEnd(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG64 Begin,
                      ULONG BytesDone)
{
    if (!Context->Hardware.DownloadMeasureArmed || Begin == 0)
        return;
    Context->Hardware.DownloadWriteTicks +=
        (ULONG64)KeQueryPerformanceCounter(NULL).QuadPart - Begin;
    Context->Hardware.DownloadWriteBytes += BytesDone;
}

/*
 * ONE posted word through BAR2, verdict taken with no faultable step:
 *
 *   1. W1C the PCI Status error bits and read them back clear (config
 *      space, root-complex terminated -- cannot abort, cannot wedge).
 *   2. ONE posted 32-bit write of a non-zero pattern to BAR2 + RamBase.
 *      Posted, so it cannot abort; a single word is also the minimum
 *      possible exposure to the 2026-08-01 "no fault, no forward progress"
 *      state -- and the preconditions (sys_mem edge + two-ended gate) are
 *      the same ones under which BAR2 writes have been performed on this
 *      part since the 0.68 SSRESET path.
 *   3. Read PCI Status back: a latched error is the endpoint refusing the
 *      write -- refuse the route.
 *   4. Read the word back through the BACKPLANE WINDOW, whose reads the
 *      two-ended gate has already licensed this start. The gate's own probe
 *      left 0 at RamBase moments earlier, so a dropped BAR2 write reads 0
 *      here and cannot false-positive.
 *
 * Non-destructive by construction: RamBase is the first word the image copy
 * overwrites immediately afterwards, whichever route carries it.
 *
 * Every rung stamps download_route_detail, so a refused route names its
 * rung in the record.
 */
static BOOLEAN
TcmDirectProveBar2Decode(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    const ULONG pattern = 0x42415232u; /* 'BAR2', non-zero on purpose. */
    ULONG statusPre = 0;
    ULONG confirm = 0;
    ULONG statusPost = 0;
    UCHAR readback[4];
    ULONG readbackWord;
    ULONG offset = Context->Hardware.RamBase;

    if (!TcmDirectWritePlanned(Context, offset, (ULONG)sizeof(ULONG))) {
        Context->StartTelemetry.download_route_detail |=
            APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_PLAN_REFUSED;
        return FALSE;
    }

    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &statusPre))) {
        Context->StartTelemetry.download_route_detail |=
            APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_STATUS_UNREADABLE;
        return FALSE;
    }
    (VOID)AppleBcmWifiConfigWrite32(
        Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS,
        statusPre | APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK);
    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &confirm)) ||
        (confirm & APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK) != 0u) {
        Context->StartTelemetry.download_route_detail |=
            APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_STATUS_UNREADABLE;
        return FALSE;
    }

    *(volatile ULONG *)((volatile UCHAR *)Context->Bar2 + offset) = pattern;
    KeMemoryBarrier();
    Context->StartTelemetry.download_route_detail |=
        APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_WRITTEN;

    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &statusPost))) {
        Context->StartTelemetry.download_route_detail |=
            APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_STATUS_UNREADABLE;
        return FALSE;
    }
    if ((statusPost & APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK) != 0u) {
        /* Leave the error bits clean for the two-ended gate's own reads. */
        (VOID)AppleBcmWifiConfigWrite32(
            Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS,
            statusPost | APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK);
        Context->StartTelemetry.download_route_detail |=
            APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_ABORT_LATCHED;
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "direct-download probe: the endpoint REFUSED a posted BAR2 "
               "write at TCM+0x%08lx (Status 0x%08lx). Falling back to the "
               "windowed backplane copy; no read was issued\n",
               offset, statusPost);
        return FALSE;
    }

    if (!TcmBackplaneCopyOut(Context, offset, readback,
                             (ULONG)sizeof(readback)))
        return FALSE;
    readbackWord = (ULONG)readback[0] | ((ULONG)readback[1] << 8) |
                   ((ULONG)readback[2] << 16) | ((ULONG)readback[3] << 24);
    if (readbackWord != pattern) {
        Context->StartTelemetry.download_route_detail |=
            APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_READBACK_MISMATCH;
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "direct-download probe: BAR2 accepted a posted write of "
               "0x%08lx at TCM+0x%08lx with no abort and the window read "
               "back 0x%08lx. BAR2 answers and does not store; windowed "
               "fallback\n",
               pattern, offset, readbackWord);
        return FALSE;
    }
    Context->StartTelemetry.download_route_detail |=
        APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_PROVEN;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "direct-download probe PROVEN: a posted BAR2 word at TCM+0x%08lx "
           "latched no error and read back exactly through the licensed "
           "window. The bulk copy takes the direct route\n",
           offset);
    return TRUE;
}

/*
 * Which route, if any, this access takes.
 *
 * There is NO FALLBACK by design. A driver that tried BAR2 and then quietly
 * retried through the backplane would make the two routes' failures
 * indistinguishable in the record -- and on this part a failed BAR2 access is
 * not something you get to retry after, it is a hang or a bugcheck. The
 * backend is chosen once, per start, by AppleBcmWifiHwProbeTcmAperture(), and
 * every accessor obeys it.
 *
 * (0.72.0.0 adds ONE recorded exception, for WRITES during the download
 * only: see the direct-BAR2 block above. The decision is still once-per-
 * start and fully receipted; reads keep the doctrine verbatim.)
 */
static ULONG
TcmSelectedBackend(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    return Context->Hardware.TcmBackend;
}

static BOOLEAN
TcmRead32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset, PULONG Value)
{
    if (TcmSelectedBackend(Context) ==
        (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
        UCHAR bytes[4];

        if (!TcmBackplaneCopyOut(Context, Offset, bytes, sizeof(bytes)))
            return FALSE;
        *Value = (ULONG)bytes[0] | ((ULONG)bytes[1] << 8) |
                 ((ULONG)bytes[2] << 16) | ((ULONG)bytes[3] << 24);
        return TRUE;
    }
    if (!AppleBcmWifiAccessIsNaturallyAligned(Offset, 4u)) {
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_MISALIGNED);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "refusing a 32-bit TCM read at TCM+0x%08lx: not 4-byte "
               "aligned, and BAR2 is Device memory\n",
               Offset);
        return FALSE;
    }
    if (!TcmInRange(Context, Offset, sizeof(ULONG)))
        return FALSE;
    *Value = HwRead32(Context, Context->Bar2, Offset);
    return TRUE;
}

static BOOLEAN
TcmWrite32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset, ULONG Value)
{
    if (TcmSelectedBackend(Context) ==
        (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
        UCHAR bytes[4];
        ULONG64 begin;
        BOOLEAN written;

        bytes[0] = (UCHAR)(Value & 0xffu);
        bytes[1] = (UCHAR)((Value >> 8) & 0xffu);
        bytes[2] = (UCHAR)((Value >> 16) & 0xffu);
        bytes[3] = (UCHAR)((Value >> 24) & 0xffu);
        begin = TcmDownloadMeasureBegin(Context);
        if (TcmDirectWriteAllowed(Context, Offset, (ULONG)sizeof(bytes)))
            written = TcmDirectBulkCopyIn(Context, Offset, bytes,
                                          (ULONG)sizeof(bytes));
        else
            written = TcmBackplaneCopyIn(Context, Offset, bytes,
                                         (ULONG)sizeof(bytes));
        TcmDownloadMeasureEnd(Context, begin,
                              written ? (ULONG)sizeof(bytes) : 0u);
        return written;
    }
    if (!AppleBcmWifiAccessIsNaturallyAligned(Offset, 4u)) {
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_MISALIGNED);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "refusing a 32-bit TCM write at TCM+0x%08lx: not 4-byte "
               "aligned, and BAR2 is Device memory\n",
               Offset);
        return FALSE;
    }
    if (!TcmInRange(Context, Offset, sizeof(ULONG)))
        return FALSE;
    HwWrite32(Context, Context->Bar2, Offset, Value);
    return TRUE;
}

static BOOLEAN
TcmRead16(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset, PUSHORT Value)
{
    if (TcmSelectedBackend(Context) ==
        (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
        UCHAR bytes[2];

        if (!TcmBackplaneCopyOut(Context, Offset, bytes, sizeof(bytes)))
            return FALSE;
        *Value = (USHORT)((USHORT)bytes[0] | ((USHORT)bytes[1] << 8));
        return TRUE;
    }
    if (!AppleBcmWifiAccessIsNaturallyAligned(Offset, 2u)) {
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_MISALIGNED);
        return FALSE;
    }
    if (!TcmInRange(Context, Offset, sizeof(USHORT)))
        return FALSE;
    *Value = HwRead16(Context, Context->Bar2, Offset);
    return TRUE;
}

static BOOLEAN
TcmWrite16(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset, USHORT Value)
{
    if (TcmSelectedBackend(Context) ==
        (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
        UCHAR bytes[2];
        ULONG64 begin;
        BOOLEAN written;

        bytes[0] = (UCHAR)(Value & 0xffu);
        bytes[1] = (UCHAR)((Value >> 8) & 0xffu);
        begin = TcmDownloadMeasureBegin(Context);
        if (TcmDirectWriteAllowed(Context, Offset, (ULONG)sizeof(bytes)))
            written = TcmDirectBulkCopyIn(Context, Offset, bytes,
                                          (ULONG)sizeof(bytes));
        else
            written = TcmBackplaneCopyIn(Context, Offset, bytes,
                                         (ULONG)sizeof(bytes));
        TcmDownloadMeasureEnd(Context, begin,
                              written ? (ULONG)sizeof(bytes) : 0u);
        return written;
    }
    if (!AppleBcmWifiAccessIsNaturallyAligned(Offset, 2u)) {
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_MISALIGNED);
        return FALSE;
    }
    if (!TcmInRange(Context, Offset, sizeof(USHORT)))
        return FALSE;
    HwWrite16(Context, Context->Bar2, Offset, Value);
    return TRUE;
}

/* ==========================================================================
 * Ring-index accessors (0.71.0.0)
 *
 * The one place a ring index slot is ever dereferenced, mirroring the
 * reference's devinfo->read_ptr/write_ptr dispatch (pcie.c:1422-1436):
 * brcmf_pcie_read/write_tcm16 in TCM mode, brcmf_pcie_read/write_idx --
 * a bare u16 access into the host DMA index buffer -- in DMA-index mode
 * (pcie.c:601-617). Slot is a TCM address in TCM mode and a byte offset
 * into hw->IndexBufferVirtual in DMA mode; see APPLE_BCM_WIFI_RING.
 *
 * The u16 access is deliberate for BOTH dma_idx_sz values, exactly as the
 * reference does it: brcmf_pcie_read_idx/write_idx use u16 pointers even
 * when dma_idx_sz == 4 (pcie.c:601-617). That is sound only because the
 * buffer is zero-initialised, indices never exceed a ring depth, and the
 * layout is little-endian -- FLAGGED in the result note as
 * reference-faithful rather than independently derived.
 *
 * Coherency: the arena is MmCached on an I/O-coherent root port (see the
 * cache-attribute note in AppleBcmDartClient.h), so no cache maintenance is
 * needed -- only ordering. The write side issues a release barrier BEFORE
 * the index store (the descriptor must be globally visible before the index
 * that publishes it) and another after it, so the store is visible before
 * any doorbell MMIO that follows. The read side issues an acquire barrier
 * AFTER the index load, before the caller consumes ring items at that
 * index. In TCM mode both fall through to the existing TcmRead16/TcmWrite16
 * conventions unchanged.
 *
 * Fail-closed: a DMA-mode slot outside the index buffer is refused, never
 * clamped -- the same companion-bit discipline every TCM refusal follows.
 * ========================================================================== */

static BOOLEAN
AppleBcmWifiRingIndexRead16(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Slot,
                            PUSHORT Value)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;

    if (hw->DmaIndexMode) {
        if (hw->IndexBufferVirtual == NULL ||
            (SIZE_T)Slot + sizeof(USHORT) > hw->IndexBufferSize)
            return FALSE;
        *Value = *(volatile USHORT *)(hw->IndexBufferVirtual + Slot);
        AppleBcmDartArenaReadBarrier();
        return TRUE;
    }
    return TcmRead16(Context, Slot, Value);
}

static BOOLEAN
AppleBcmWifiRingIndexWrite16(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Slot,
                             USHORT Value)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;

    if (hw->DmaIndexMode) {
        if (hw->IndexBufferVirtual == NULL ||
            (SIZE_T)Slot + sizeof(USHORT) > hw->IndexBufferSize)
            return FALSE;
        AppleBcmDartArenaWriteBarrier();
        *(volatile USHORT *)(hw->IndexBufferVirtual + Slot) = Value;
        AppleBcmDartArenaWriteBarrier();
        return TRUE;
    }
    return TcmWrite16(Context, Slot, Value);
}

static BOOLEAN
TcmCopyIn(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
          const UCHAR *Source, ULONG Length)
{
    ULONG index;

    if (TcmSelectedBackend(Context) ==
        (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
        ULONG64 begin = TcmDownloadMeasureBegin(Context);
        BOOLEAN copied;

        /* The 0.72 bulk path: this is the dispatch that carries the 2.27 MB
         * image and the trailer, i.e. the boot-time stall itself. */
        if (TcmDirectWriteAllowed(Context, Offset, Length))
            copied = TcmDirectBulkCopyIn(Context, Offset, Source, Length);
        else
            copied = TcmBackplaneCopyIn(Context, Offset, Source, Length);
        TcmDownloadMeasureEnd(Context, begin, copied ? Length : 0u);
        return copied;
    }
    if (!TcmInRange(Context, Offset, Length))
        return FALSE;
    /*
     * 32-bit stores wherever possible. memcpy_toio on the Linux side is a
     * byte/word loop for the same reason: the TCM aperture behaves like MMIO
     * and unaligned or oversized bursts are not guaranteed to be decoded.
     *
     * ALIGNMENT (2026-08-01). The word loop may only start once
     * Offset + index is 4-aligned. Nothing guarantees Offset is: the firmware
     * image is 2 270 871 bytes, so every address derived from "just past the
     * image" is odd, and a 32-bit store to an odd Device-memory address is
     * the 0x7E that took the machine down in 0.12.0.0. Byte prologue, word
     * body, byte epilogue -- which is what memcpy_toio does and what this
     * always claimed to be doing.
     */
    for (index = 0; index < Length && ((Offset + index) & 3u) != 0; index++)
        WRITE_REGISTER_UCHAR(Context->Bar2 + Offset + index, Source[index]);
    for (; index + 4 <= Length; index += 4) {
        ULONG word = (ULONG)Source[index] | ((ULONG)Source[index + 1] << 8) |
                     ((ULONG)Source[index + 2] << 16) |
                     ((ULONG)Source[index + 3] << 24);

        HwWrite32(Context, Context->Bar2, Offset + index, word);
    }
    for (; index < Length; index++)
        WRITE_REGISTER_UCHAR(Context->Bar2 + Offset + index, Source[index]);
    return TRUE;
}

static BOOLEAN
TcmCopyOut(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset, UCHAR *Dest,
           ULONG Length)
{
    ULONG index;

    if (TcmSelectedBackend(Context) ==
        (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE)
        return TcmBackplaneCopyOut(Context, Offset, Dest, Length);
    if (!TcmInRange(Context, Offset, Length))
        return FALSE;
    /* Same three-phase shape as TcmCopyIn, for the same reason: a read at an
     * unaligned Device-memory address faults exactly as a write does. */
    for (index = 0; index < Length && ((Offset + index) & 3u) != 0; index++)
        Dest[index] = READ_REGISTER_UCHAR(Context->Bar2 + Offset + index);
    for (; index + 4 <= Length; index += 4) {
        ULONG word = HwRead32(Context, Context->Bar2, Offset + index);

        Dest[index] = (UCHAR)(word & 0xffu);
        Dest[index + 1] = (UCHAR)((word >> 8) & 0xffu);
        Dest[index + 2] = (UCHAR)((word >> 16) & 0xffu);
        Dest[index + 3] = (UCHAR)((word >> 24) & 0xffu);
    }
    for (; index < Length; index++)
        Dest[index] = READ_REGISTER_UCHAR(Context->Bar2 + Offset + index);
    return TRUE;
}

/*
 * memset_io() over TCM. Step 7 of the signed-boot order: "Clear unused TCM."
 *
 * Upstream calls this optional -- "This isn't really necessary, but it makes
 * debugging memory dumps a lot easier since we don't get a bunch of junk
 * filling up the free space" (pcie.c:2094-2097). It is done here anyway, and
 * not only for the debugging reason: the region being cleared is the
 * bootloader's heap and stack, and leaving whatever the previous boot (or
 * iBoot) left there is the sort of difference that makes a signed-boot failure
 * intermittent.
 *
 * One 32-bit store per word through the same bounded path as every other TCM
 * access; ~700 KiB on this part, all posted writes.
 */
static BOOLEAN
TcmZero(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset, ULONG Length)
{
    ULONG index;

    if (Length == 0)
        return TRUE;
    if (TcmSelectedBackend(Context) ==
        (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
        /*
         * The backplane route has no memset primitive and deliberately does
         * not grow one: a third way to reach the hardware is exactly what the
         * choke-point discipline exists to prevent. A page of zeros pushed
         * through the same CopyIn every other write uses costs one 4 KiB
         * stack-free buffer and reuses every bound that path already applies.
         *
         * (0.72.0.0: when the download's direct route is armed, the clear
         * takes TcmDirectBulkZero() -- the same planner bound, the same
         * posted stores, ~700 KiB without 2 800 zero-page pushes.)
         */
        static const UCHAR zeros[256] = {0};
        ULONG done = 0;
        ULONG64 begin = TcmDownloadMeasureBegin(Context);
        BOOLEAN cleared = TRUE;

        if (TcmDirectWriteAllowed(Context, Offset, Length)) {
            cleared = TcmDirectBulkZero(Context, Offset, Length);
            TcmDownloadMeasureEnd(Context, begin, cleared ? Length : 0u);
            return cleared;
        }
        while (done < Length) {
            ULONG chunk = Length - done;

            if (chunk > sizeof(zeros))
                chunk = (ULONG)sizeof(zeros);
            if (!TcmBackplaneCopyIn(Context, Offset + done, zeros, chunk)) {
                cleared = FALSE;
                break;
            }
            done += chunk;
        }
        TcmDownloadMeasureEnd(Context, begin, done);
        return cleared;
    }
    if (!TcmInRange(Context, Offset, Length))
        return FALSE;
    /*
     * THIS LOOP IS THE 0.12.0.0 BUGCHECK. It used to begin the 32-bit store
     * loop at `Offset` unconditionally, and its only caller passes
     * RamBase + FirmwareLength = 0x200000 + 0x22a697 = 0x42a697 -- because
     * the staged tokara.trx is 2 270 871 bytes, which is not a multiple of
     * four. The very first store was `str w8, [x9]` to an odd Device-memory
     * address: STATUS_DATATYPE_MISALIGNMENT, 0x7E, machine down, at device
     * start. Upstream is immune only because memset_io() is byte-granular
     * (pcie.c:2098-2099).
     */
    for (index = 0; index < Length && ((Offset + index) & 3u) != 0; index++)
        WRITE_REGISTER_UCHAR(Context->Bar2 + Offset + index, 0);
    for (; index + 4 <= Length; index += 4)
        HwWrite32(Context, Context->Bar2, Offset + index, 0);
    for (; index < Length; index++)
        WRITE_REGISTER_UCHAR(Context->Bar2 + Offset + index, 0);
    return TRUE;
}

/* ==========================================================================
 * PCI config space + the dynamic backplane window
 * ========================================================================== */

NTSTATUS
AppleBcmWifiConfigRead32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                         PULONG Value)
{
    ULONG got;

    if (!Context->BusInterfaceAcquired ||
        Context->BusInterface.GetBusData == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    got = Context->BusInterface.GetBusData(Context->BusInterface.Context,
                                           PCI_WHICHSPACE_CONFIG, Value,
                                           Offset, sizeof(*Value));
    return got == sizeof(*Value) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

NTSTATUS
AppleBcmWifiConfigWrite32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                          ULONG Value)
{
    ULONG set;

    if (!Context->BusInterfaceAcquired ||
        Context->BusInterface.SetBusData == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    set = Context->BusInterface.SetBusData(Context->BusInterface.Context,
                                           PCI_WHICHSPACE_CONFIG, &Value,
                                           Offset, sizeof(Value));
    return set == sizeof(Value) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

/*
 * ==========================================================================
 * THE ONE PLACE A BAR0 ADDRESS IS FORMED.
 * ==========================================================================
 *
 * The windowing rule, cited from brcmf_pcie_buscore_prep_addr()
 * (pcie.c:2192-2200):
 *     ret_addr = addr & (BRCMF_PCIE_BAR0_REG_SIZE - 1);
 *     addr    &= ~(BRCMF_PCIE_BAR0_REG_SIZE - 1);
 *     pci_write_config_dword(pdev, BRCMF_PCIE_BAR0_WINDOW, addr);
 * with BRCMF_PCIE_BAR0_REG_SIZE == 0x1000 (pcie.c:127) and
 * BRCMF_PCIE_BAR0_WINDOW == 0x80 (pcie.c:126).
 *
 * The arithmetic itself lives in AppleBcmWifiPlanWindowedAccess() in
 * AppleBcmWifiCore.c so it can be tested exhaustively on the host. This
 * function is the only thing in the driver that turns its answer into an
 * actual BAR0 dereference, so every windowed access -- chip id, eromptr, the
 * EROM snapshot, core wrappers, the OTP -- passes through here.
 *
 * WHAT THE READBACK IS, AND WHY THIS DRIVER DIVERGES FROM brcmfmac ON IT.
 *
 * brcmf_pcie_select_core() (pcie.c:637-649) reads config 0x80 back, rewrites
 * it once on a mismatch, and then PROCEEDS regardless:
 *
 *     pci_write_config_dword(pdev, BRCMF_PCIE_BAR0_WINDOW, bar0_win);
 *     if (pci_read_config_dword(pdev, BRCMF_PCIE_BAR0_WINDOW, &bar0_win) == 0)
 *             if (bar0_win != core->base)
 *                     pci_write_config_dword(pdev, BRCMF_PCIE_BAR0_WINDOW,
 *                                            core->base);
 *
 * The retry is copied exactly. The "proceed regardless" is not, and the
 * reason is a platform difference, not a disagreement about the hardware:
 *
 *   On the systems brcmfmac runs on, reading through a mis-programmed window
 *   yields a wrong value or 0xffffffff, and the driver recovers. Here, an
 *   MMIO read the endpoint does not decode is an Unsupported Request that
 *   arrives as a SYNCHRONOUS EXTERNAL ABORT (ESR EC=0x24, DFSC 0b010000),
 *   m1n1's hypervisor traps it, and the ENTIRE GUEST STOPS -- MEASURED on
 *   J414s on 2026-07-31, and twice before that at the m1n1 proxy while
 *   capturing OTP (the m1n1 OTP capture path, read_mmio_bytes()'s
 *   comment). A wedged machine needing a physical power cycle is strictly
 *   worse than a bring-up that stops with a named status.
 *
 * So: if the window did not read back after the rewrite, the access is not
 * issued and APPLE_BCM_WIFI_BACKPLANE_WINDOW_READBACK is published. The
 * count is still kept, because a non-zero count with a successful bring-up
 * would mean something transient and is worth seeing.
 *
 * The EROM-places-ChipCommon-at-SI_ENUM_BASE check in
 * AppleBcmWifiHwIdentify() remains as the stronger, semantic proof that the
 * window works. It is a better test; it just cannot run before the first
 * read, which is the one this guard protects.
 */
static NTSTATUS
AppleBcmWifiWindowedPrepare(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            ULONG BackplaneAddress, ULONG Length,
                            ULONG AccessWidth, PULONG PageOffset)
{
    uint32_t pageBase = 0;
    uint32_t pageOffset = 0;
    ULONG readback = 0;
    ULONG attempt;
    NTSTATUS status;

    if (Context->Bar0 == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (!HwBarGateOpen(Context))
        return STATUS_POWER_STATE_INVALID;
    /*
     * ALIGNMENT, CHECKED BEFORE THE WINDOW IS EVEN MOVED (2026-08-01).
     * AppleBcmWifiPlanWindowedAccess() decides whether an access is inside a
     * window the endpoint decodes; it says nothing about whether the address
     * is legal for the WIDTH being used, and on ARM64 Device memory that is a
     * second, independent way to take the machine down -- as 0.12.0.0 proved
     * with a 0x7E at device start. AccessWidth is the width of the individual
     * register accesses the caller will issue, NOT the total Length: the OTP
     * reader sweeps 0x2a0 bytes as 16-bit reads and needs 2-byte alignment,
     * while a single register read of 4 bytes needs 4.
     */
    if (!AppleBcmWifiAccessIsNaturallyAligned(BackplaneAddress, AccessWidth)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "refusing a %lu-byte-wide windowed access at backplane "
               "0x%08lx: the address is not naturally aligned for that width. "
               "BAR0 is Device memory on ARM64, so this would raise "
               "STATUS_DATATYPE_MISALIGNMENT and bugcheck. No window was "
               "moved and no access was issued\n",
               AccessWidth, BackplaneAddress);
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_ACCESS_MISALIGNED);
        return STATUS_DATATYPE_MISALIGNMENT;
    }
    if (!AppleBcmWifiPlanWindowedAccess(BackplaneAddress, Length,
                                        Context->Bar0Length, &pageBase,
                                        &pageOffset)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "refusing a windowed access of %lu byte(s) at backplane "
               "0x%08lx: it is not representable inside the 0x%x-byte BAR0 "
               "window (BAR0 is 0x%lx bytes). No read was issued\n",
               Length, BackplaneAddress, APPLE_BCM_WIFI_BAR0_WINDOW_GRANULE,
               Context->Bar0Length);
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_WINDOW_OUT_OF_RANGE);
        return STATUS_INVALID_PARAMETER;
    }

    for (attempt = 0; attempt < 2; attempt++) {
        status = AppleBcmWifiConfigWrite32(
            Context, APPLE_BCM_WIFI_PHYS_BAR0_BACKPLANE_WINDOW, pageBase);
        if (!NT_SUCCESS(status))
            return status;
        status = AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PHYS_BAR0_BACKPLANE_WINDOW, &readback);
        if (!NT_SUCCESS(status))
            return status;
        if (readback == pageBase) {
            if (PageOffset != NULL)
                *PageOffset = pageOffset;
            return STATUS_SUCCESS;
        }
    }

    Context->Hardware.WindowReadbackMismatches++;
    HW_LOG(DPFLTR_ERROR_LEVEL,
           "backplane window readback 0x%08lx != 0x%08lx after a rewrite "
           "(mismatch #%lu). brcmf_pcie_select_core() proceeds here; this "
           "driver must not, because a read through an unknown window that "
           "the endpoint does not decode is an external abort that m1n1 traps "
           "and the guest never returns from. No access issued\n",
           readback, (ULONG)pageBase,
           (ULONG)Context->Hardware.WindowReadbackMismatches);
    AppleBcmWifiSetBackplaneDetail(Context,
                                   APPLE_BCM_WIFI_BACKPLANE_WINDOW_READBACK);
    return STATUS_DEVICE_PROTOCOL_ERROR;
}

NTSTATUS
AppleBcmWifiSelectBackplaneWindow(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  ULONG BackplaneAddress, PULONG PageOffset)
{
    return AppleBcmWifiWindowedPrepare(Context, BackplaneAddress,
                                       (ULONG)sizeof(ULONG),
                                       (ULONG)sizeof(ULONG), PageOffset);
}

NTSTATUS
AppleBcmWifiBackplaneRead32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            ULONG BackplaneAddress, PULONG Value)
{
    ULONG pageOffset = 0;
    NTSTATUS status = AppleBcmWifiWindowedPrepare(
        Context, BackplaneAddress, (ULONG)sizeof(ULONG),
        (ULONG)sizeof(ULONG), &pageOffset);

    if (!NT_SUCCESS(status))
        return status;
    *Value = HwRead32(Context, Context->Bar0, pageOffset);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmWifiBackplaneWrite32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                             ULONG BackplaneAddress, ULONG Value)
{
    ULONG pageOffset = 0;
    NTSTATUS status = AppleBcmWifiWindowedPrepare(
        Context, BackplaneAddress, (ULONG)sizeof(ULONG),
        (ULONG)sizeof(ULONG), &pageOffset);

    if (!NT_SUCCESS(status))
        return status;
    HwWrite32(Context, Context->Bar0, pageOffset, Value);
    return STATUS_SUCCESS;
}

/*
 * Bulk 32-bit read, split at the 4 KiB window boundary. The split is what
 * makes each individual access satisfy AppleBcmWifiPlanWindowedAccess(); the
 * planner then re-checks it rather than trusting the split arithmetic, so a
 * mistake here is a refusal and not an out-of-window read.
 *
 * This is the EROM snapshot's reader. APPLE_BCM_WIFI_EROM_MAX_WORDS is 1024
 * (4 KiB) and that remains SAFE at this size for a reason that has nothing to
 * do with the count: the count only decides how many legal, window-bounded
 * reads are issued, never how far a single one may reach. Raising it further
 * would issue more windows, not a wider access. The walk's own termination is
 * the EROM's end-of-table descriptor, and running out of snapshot before
 * finding one is reported as words_exhausted rather than treated as success.
 */
NTSTATUS
AppleBcmWifiReadBackplaneWords(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               ULONG BackplaneAddress, uint32_t *Buffer,
                               ULONG WordCount)
{
    ULONG remaining = WordCount;
    ULONG address = BackplaneAddress;
    uint32_t *out = Buffer;
    NTSTATUS status = STATUS_SUCCESS;

    while (remaining > 0) {
        ULONG pageOffset = 0;
        ULONG wordsThisPage =
            (APPLE_BCM_WIFI_BAR0_WINDOW_GRANULE -
             (address & (APPLE_BCM_WIFI_BAR0_WINDOW_GRANULE - 1u))) /
            4u;
        ULONG i;

        if (wordsThisPage > remaining)
            wordsThisPage = remaining;
        status = AppleBcmWifiWindowedPrepare(Context, address,
                                             wordsThisPage * 4u,
                                             (ULONG)sizeof(ULONG),
                                             &pageOffset);
        if (!NT_SUCCESS(status))
            break;
        for (i = 0; i < wordsThisPage; i++)
            out[i] = HwRead32(Context, Context->Bar0, pageOffset + i * 4u);
        out += wordsThisPage;
        address += wordsThisPage * 4u;
        remaining -= wordsThisPage;
    }
    return status;
}

/*
 * The OTP shadow reader.
 *
 * 16-bit reads, because that is what brcmf_pcie_read_otp() does:
 *     otp[idx] = brcmf_pcie_read_reg16(devinfo, base + 2 * idx);
 * (pcie.c:2115). The region is a SROM shadow, and the reference driver reads
 * it a half-word at a time; this one does not second-guess that.
 *
 * The region must fit in a single window. Both regions brcmfmac defines do
 * (see AppleBcmWifiOtpResolveRegion()), and requiring it here means the OTP
 * read can never be the thing that walks a window forward into an address
 * nothing enumerated -- which is exactly how the 2026-07-31 freeze happened.
 */
NTSTATUS
AppleBcmWifiReadBackplaneOtpWords16(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                    ULONG BackplaneAddress, PUCHAR Buffer,
                                    ULONG ByteCount)
{
    ULONG pageOffset = 0;
    ULONG index;
    NTSTATUS status;

    if (Buffer == NULL || ByteCount == 0 || (ByteCount % 2u) != 0)
        return STATUS_INVALID_PARAMETER;
    /* 16-bit sweep: 2-byte alignment is what this needs and all it needs
     * (pcie.c:2115 reads the OTP shadow a half-word at a time). */
    status = AppleBcmWifiWindowedPrepare(Context, BackplaneAddress, ByteCount,
                                         (ULONG)sizeof(USHORT), &pageOffset);
    if (!NT_SUCCESS(status))
        return status;

    /* Serialized little-endian so the TLV parser sees the same byte stream as
     * the m1n1 OTP capture path's read_mmio_bytes(). */
    for (index = 0; index < ByteCount; index += 2) {
        USHORT half = HwRead16(Context, Context->Bar0, pageOffset + index);

        Buffer[index + 0] = (UCHAR)(half & 0xffu);
        Buffer[index + 1] = (UCHAR)((half >> 8) & 0xffu);
    }
    return STATUS_SUCCESS;
}


/*
 * Read/write a PCIe2 register through the latched window. Safe at any IRQL
 * because it performs no config-space access. Refuses to touch anything before
 * the window has been latched, so an ordering mistake is a logged no-op rather
 * than a read of whatever core the window happened to be pointing at.
 */
/*
 * The bound here is the 4 KiB WINDOW, not BAR0's length. BAR0 is 0x10000 on
 * J414s, so bounding by it would have accepted an offset of, say, 0x8000 --
 * which is not part of the latched PCIe2 page at all and would be a read of
 * whatever fixed sub-aperture happens to live there, or of nothing. Every
 * register in APPLE_BCM_WIFI_PCIE2_* is <= 0xc34, comfortably inside 0xfff.
 */
/*
 * WHY THIS IS A SUBTRACTION AND NOT AN ADDITION.
 *
 * This used to read
 *     Offset + sizeof(ULONG) > APPLE_BCM_WIFI_BAR0_WINDOW_GRANULE
 * which is a ULONG addition and therefore wraps: Offset 0xfffffffc gives
 * 0xfffffffc + 4 == 0, which is <= 0x1000, so the bound PASSED and the
 * dereference went ahead at BAR0 + 0xfffffffc. Every caller today passes a
 * compile-time constant <= 0xc34, so this was latent rather than live -- but
 * it is the identical shape to the bound that actually froze the guest, and
 * "no caller does that yet" is not a property the compiler enforces.
 *
 * The subtraction form is the one AppleBcmWifiPlanTcmAccess() uses for BAR2:
 * refuse an over-long access FIRST, then subtract, so nothing can wrap.
 */
static BOOLEAN
Pcie2LatchedAccessOk(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                     ULONG AccessLength)
{
    if (!Context->Hardware.Pcie2WindowLatched || Context->Bar0 == NULL ||
        !HwBarGateOpen(Context))
        return FALSE;
    return (BOOLEAN)AppleBcmWifiPlanLatchedAccess(
        (uint32_t)Offset, (uint32_t)AccessLength,
        (uint32_t)Context->Bar0Length);
}

/*
 * WHY THIS RETURNS BOOLEAN INSTEAD OF THE VALUE.
 *
 * It used to return 0 when it refused. 0 is a perfectly ordinary value for
 * MAILBOXINT -- it is what "no interrupt is pending" looks like -- so a
 * refusal was indistinguishable from real data, and a correct refusal would
 * have produced a confidently wrong conclusion in AppleBcmWifiHwIsr(): "the
 * device did not raise this" rather than "the driver declined to look". A
 * guard that fabricates plausible data is worse than no guard, because it
 * removes the evidence that it fired.
 *
 * Now the refusal is a FALSE the caller must handle and a named telemetry
 * code, and *Value is left untouched.
 */
static BOOLEAN
Pcie2Read32Latched(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                   PULONG Value)
{
    if (!Pcie2LatchedAccessOk(Context, Offset, sizeof(ULONG))) {
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_LATCHED_ACCESS_REFUSED);
        return FALSE;
    }
    *Value = HwRead32(Context, Context->Bar0, Offset);
    return TRUE;
}

static BOOLEAN
Pcie2Write32Latched(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                    ULONG Value)
{
    if (!Pcie2LatchedAccessOk(Context, Offset, sizeof(ULONG))) {
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_LATCHED_ACCESS_REFUSED);
        return FALSE;
    }
    HwWrite32(Context, Context->Bar0, Offset, Value);
    return TRUE;
}

/*
 * ==========================================================================
 * THE FIXED BAR0+0x2000 PCIe2 APERTURE -- THE BACKPLANE BACKEND'S DOORBELL
 * PATH.
 * ==========================================================================
 *
 * The backplane TCM backend cannot latch the config-0x80 window on the PCIe2
 * core: the latch is a promise that nothing moves the window again, and on
 * that backend EVERY ring-index access moves it. So its doorbell, mask and
 * host-ready writes go through the aperture m1n1's tracer measured at
 * BAR0+0x2000..0x2fff (trace_wlan.py:547-560, produced by watching macOS's
 * own driver on BCM4388): a fixed decode of the PCIe2 register page, no
 * window involved, IRQL-independent by construction.
 *
 * NOT taken on faith even so. AppleBcmWifiHwVerifyFixedPcie2Aperture() reads
 * MAILBOXINT, MAILBOXMASK and INTMASK through BOTH routes -- the windowed
 * path this driver has used for every register it has ever trusted, and the
 * fixed aperture -- and the backend refuses the no-latch mode unless all
 * three agree. AppleBcmWifiHwProbeMailbox() has read this aperture on every
 * completion-poll iteration since 0.15.0.0 without incident, so the reads
 * themselves are proven survivable on this die; what the cross-check adds is
 * that they return THE SAME REGISTERS the windowed path names.
 */
static BOOLEAN
Pcie2FixedAccessOk(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                   ULONG AccessLength)
{
    ULONG absolute;

    if (Context->Bar0 == NULL || !Context->Hardware.FixedPcie2Verified ||
        !HwBarGateOpen(Context))
        return FALSE;
    /* Same subtraction-form bound as Pcie2LatchedAccessOk, for the same
     * wrap reason: the offset must sit inside the 4 KiB PCIe2 page. */
    if (AccessLength == 0 ||
        AccessLength > APPLE_BCM_WIFI_BAR0_WINDOW_GRANULE ||
        Offset > APPLE_BCM_WIFI_BAR0_WINDOW_GRANULE - AccessLength)
        return FALSE;
    absolute = APPLE_BCM_WIFI_PHYS_BAR0_PCIE2_OFFSET + Offset;
    if (Context->Bar0Length < AccessLength ||
        absolute > Context->Bar0Length - AccessLength)
        return FALSE;
    return TRUE;
}

static BOOLEAN
Pcie2Read32Fixed(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                 PULONG Value)
{
    if (!Pcie2FixedAccessOk(Context, Offset, sizeof(ULONG)))
        return FALSE;
    *Value = HwRead32(Context, Context->Bar0,
                      APPLE_BCM_WIFI_PHYS_BAR0_PCIE2_OFFSET + Offset);
    return TRUE;
}

static BOOLEAN
Pcie2Write32Fixed(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
                  ULONG Value)
{
    if (!Pcie2FixedAccessOk(Context, Offset, sizeof(ULONG)))
        return FALSE;
    HwWrite32(Context, Context->Bar0, APPLE_BCM_WIFI_PHYS_BAR0_PCIE2_OFFSET + Offset,
              Value);
    return TRUE;
}

/*
 * Route a PCIe2 register access down whichever path is live this start:
 * the latched window when it is latched (the BAR2 backend's steady state),
 * else the verified fixed aperture (the backplane backend's). Exactly one of
 * the two is ever armed, so this is a selection, not a fallback -- a refusal
 * on the armed path is reported, never retried on the other.
 */
static BOOLEAN
Pcie2Read32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
            PULONG Value)
{
    if (Context->Hardware.FixedPcie2Verified)
        return Pcie2Read32Fixed(Context, Offset, Value);
    if (Context->Hardware.Pcie2WindowLatched)
        return Pcie2Read32Latched(Context, Offset, Value);
    return FALSE;
}

static BOOLEAN
Pcie2Write32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Offset,
             ULONG Value)
{
    if (Context->Hardware.FixedPcie2Verified)
        return Pcie2Write32Fixed(Context, Offset, Value);
    if (Context->Hardware.Pcie2WindowLatched)
        return Pcie2Write32Latched(Context, Offset, Value);
    return FALSE;
}

/*
 * The cross-check that arms the fixed aperture. PASSIVE_LEVEL, window NOT
 * latched: each register is read first through the windowed path (a config
 * write + a BAR0 read, the route every trusted register in this driver has
 * come through) and then through the fixed aperture, and all three pairs
 * must agree. Registers chosen because all three are readable, live in the
 * PCIe2 page, and are not all constants: INTMASK and MAILBOXMASK hold
 * whatever the boot chain left, MAILBOXINT is live status.
 */
static NTSTATUS
AppleBcmWifiHwVerifyFixedPcie2Aperture(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    const ULONG offsets[3] = { hw->Reg.MailboxInt, hw->Reg.MailboxMask,
                               hw->Reg.IntMask };
    ULONG windowed[3];
    ULONG fixed[3];
    ULONG index;

    hw->FixedPcie2Verified = FALSE;
    if (hw->Pcie2WindowLatched || KeGetCurrentIrql() > PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    for (index = 0; index < 3; index++) {
        NTSTATUS status = AppleBcmWifiBackplaneRead32(
            Context, hw->Pcie2.base_address + offsets[index],
            &windowed[index]);

        if (!NT_SUCCESS(status)) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "fixed-aperture cross-check: the WINDOWED read of PCIe2 "
                   "+0x%03lx was refused (0x%08lx); the fixed aperture stays "
                   "unarmed\n",
                   offsets[index], status);
            return status;
        }
        if (Context->Bar0Length <
                APPLE_BCM_WIFI_PHYS_BAR0_PCIE2_OFFSET + offsets[index] +
                    sizeof(ULONG)) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        fixed[index] = HwRead32(Context, Context->Bar0,
                                APPLE_BCM_WIFI_PHYS_BAR0_PCIE2_OFFSET +
                                    offsets[index]);
    }

    /*
     * MAILBOXINT (index 0) is LIVE STATUS and may legitimately change between
     * the two reads -- a doorbell bit latching in that microsecond window
     * would fail an equality test against a perfectly healthy aperture, and a
     * spurious refusal here takes the whole datapath with it. So it is
     * compared advisorily and logged, and the verdict rests on the two
     * registers that are static at this point in bring-up (nothing has
     * written MAILBOXMASK or INTMASK yet this start).
     */
    if (windowed[1] != fixed[1] || windowed[2] != fixed[2]) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "the FIXED BAR0+0x2000 aperture does not read the same PCIe2 "
               "registers as the windowed path: mailboxint 0x%08lx/0x%08lx, "
               "mailboxmask 0x%08lx/0x%08lx, intmask 0x%08lx/0x%08lx "
               "(windowed/fixed). The aperture is NOT armed and the "
               "backplane backend cannot start its datapath\n",
               windowed[0], fixed[0], windowed[1], fixed[1], windowed[2],
               fixed[2]);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (windowed[0] != fixed[0]) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "mailboxint read 0x%08lx windowed and 0x%08lx fixed; a live "
               "status bit moved between the two samples. The static "
               "registers agree, so the aperture is still armed\n",
               windowed[0], fixed[0]);
    }

    hw->FixedPcie2Verified = TRUE;
    HW_LOG(DPFLTR_ERROR_LEVEL,
           "the FIXED BAR0+0x2000 PCIe2 aperture is MEASURED equal to the "
           "windowed path on all three probe registers (mailboxint 0x%08lx, "
           "mailboxmask 0x%08lx, intmask 0x%08lx). Doorbell and mask writes "
           "will use it; the config-0x80 window stays free for TCM\n",
           fixed[0], fixed[1], fixed[2]);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Stage 1: chip identification
 * ========================================================================== */

/*
 * Is a core out of reset with its clock on?
 *
 * Direct port of brcmf_chip_ai_iscoreup() (chip.c:264-279):
 *
 *     regdata = read32(core->wrapbase + BCMA_IOCTL);
 *     ret = (regdata & (BCMA_IOCTL_FGC | BCMA_IOCTL_CLK)) == BCMA_IOCTL_CLK;
 *     regdata = read32(core->wrapbase + BCMA_RESET_CTL);
 *     ret = ret && ((regdata & BCMA_RESET_CTL_RESET) == 0);
 *
 * Both reads are of the core's own AI WRAPPER, not of the core, which is why
 * this is safe to ask about a core that is in reset: the wrapper answers even
 * when the thing it wraps does not. That distinction is the whole reason this
 * question can be asked at all before the first TCM access.
 *
 * A read that FAILS leaves *IsUp FALSE and returns the failure: "we could not
 * tell" and "it is up" must never collapse into the same answer here.
 */
static NTSTATUS
AppleBcmWifiCoreIsUp(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                     uint32_t WrapperBase, PBOOLEAN IsUp)
{
    NTSTATUS status;
    ULONG ioctl = 0;
    ULONG resetCtl = 0;

    *IsUp = FALSE;
    status = AppleBcmWifiBackplaneRead32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL, &ioctl);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmWifiBackplaneRead32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_RESET_CTL, &resetCtl);
    if (!NT_SUCCESS(status))
        return status;

    *IsUp = (BOOLEAN)(((ioctl & (APPLE_BCM_WIFI_AI_IOCTL_FGC |
                                 APPLE_BCM_WIFI_AI_IOCTL_CLK)) ==
                       APPLE_BCM_WIFI_AI_IOCTL_CLK) &&
                      ((resetCtl & APPLE_BCM_WIFI_AI_RESET) == 0));
    return STATUS_SUCCESS;
}

/*
 * The same two wrapper registers, returned RAW.
 *
 * AppleBcmWifiCoreIsUp() collapses them into one boolean, and the sys_mem
 * gate needs three outcomes, not two -- "up", "in reset, therefore safe to
 * bring up", and "out of reset but not up, therefore unproven". That middle
 * state is invisible in the boolean. Two separate reads by two separate
 * callers would also mean deciding on one sample and acting on another, so
 * the raw pair is read once and both the boolean and the verdict are derived
 * from it.
 */
static NTSTATUS
AppleBcmWifiReadCoreState(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                          uint32_t WrapperBase, PULONG Ioctl, PULONG ResetCtl)
{
    NTSTATUS status;

    *Ioctl = 0;
    *ResetCtl = 0;
    status = AppleBcmWifiBackplaneRead32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL, Ioctl);
    if (!NT_SUCCESS(status))
        return status;
    return AppleBcmWifiBackplaneRead32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_RESET_CTL, ResetCtl);
}

/*
 * Bring a core that is ALREADY IN RESET up. Nothing else.
 *
 * This is brcmf_chip_ai_resetcore(core, 0, 0, 0) (chip.c:434-493) restricted
 * to the path that actually executes when the core is already in reset, and
 * the restriction is the entire point. The general routine begins with
 * brcmf_chip_ai_coredisable() (chip.c:455), which ASSERTS reset on a core
 * that is running (chip.c:363-375) -- the one shape of this operation that
 * could take another consumer of the die down. That half is not reachable
 * from here because it is not present here.
 *
 * AppleBcmWifiCoreReset() further down this file remains the faithful full
 * port and is what the ARM and D11 paths use. This is deliberately a second,
 * smaller function rather than a flag on that one: a flag would still leave
 * the dangerous branch in the compiled path, one wrong argument away.
 *
 * The precondition is re-verified against the silicon on entry rather than
 * trusted from the caller's earlier sample, so the decision and the action
 * cannot disagree. Mainline's own equivalent check is chip.c:359-361.
 *
 * The sequence, matched write for write:
 *   chip.c:377-381  in_reset_configure: IOCTL = reset|FGC|CLK, readback
 *                   (reset == 0 here, so FGC|CLK)
 *   chip.c:459-467  up to 51 attempts: while RESET_CTL.RESET, write 0,
 *                   then usleep_range(40, 60)
 *   chip.c:484-486  IOCTL = postreset|CLK, readback  (postreset == 0, so CLK)
 * The readbacks are load-bearing on real bcma hardware -- they order the
 * posted write -- so they are preserved rather than dropped.
 */
static NTSTATUS
AppleBcmWifiCoreBringUpFromReset(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                 uint32_t WrapperBase)
{
    ULONG value = 0;
    ULONG count;
    NTSTATUS status;

    status = AppleBcmWifiBackplaneRead32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_RESET_CTL, &value);
    if (!NT_SUCCESS(status))
        return status;
    if ((value & APPLE_BCM_WIFI_AI_RESET) == 0) {
        /* Fail closed. The caller only gets here having observed RESET set;
         * if the silicon now says otherwise, something else is driving this
         * wrapper and this driver has no business writing to it. */
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "refusing to bring up the core at wrapper 0x%08lx: it is NOT in "
               "reset (RESET_CTL=0x%08lx). This function only ever brings a "
               "core out of reset, and a core that is out of reset may be "
               "serving something\n",
               (ULONG)WrapperBase, value);
        return STATUS_INVALID_DEVICE_STATE;
    }

    /* chip.c:377-381, with reset == 0. */
    status = AppleBcmWifiBackplaneWrite32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL,
        APPLE_BCM_WIFI_AI_IOCTL_FGC | APPLE_BCM_WIFI_AI_IOCTL_CLK);
    if (!NT_SUCCESS(status))
        return status;
    (VOID)AppleBcmWifiBackplaneRead32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL, &value);

    /* chip.c:459-467. `count > 50` after the increment is 51 writes. */
    for (count = 0; count <= 50; count++) {
        status = AppleBcmWifiBackplaneRead32(
            Context, WrapperBase + APPLE_BCM_WIFI_AI_RESET_CTL, &value);
        if (!NT_SUCCESS(status))
            return status;
        if ((value & APPLE_BCM_WIFI_AI_RESET) == 0)
            break;
        status = AppleBcmWifiBackplaneWrite32(
            Context, WrapperBase + APPLE_BCM_WIFI_AI_RESET_CTL, 0);
        if (!NT_SUCCESS(status))
            return status;
        KeStallExecutionProcessor(60);
    }
    if ((value & APPLE_BCM_WIFI_AI_RESET) != 0) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "core wrapper 0x%08lx would not leave reset after 51 attempts "
               "(RESET_CTL=0x%08lx)\n",
               (ULONG)WrapperBase, value);
        /* DELIBERATE divergence from brcmfmac, which issues the final
         * postreset|CLK IOCTL write regardless (chip.c:455-466); fail-closed
         * is protective on this machine-bricking platform. */
        return STATUS_IO_TIMEOUT;
    }

    /* chip.c:484-486, with postreset == 0. */
    status = AppleBcmWifiBackplaneWrite32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL,
        APPLE_BCM_WIFI_AI_IOCTL_CLK);
    if (!NT_SUCCESS(status))
        return status;
    (VOID)AppleBcmWifiBackplaneRead32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL, &value);
    return STATUS_SUCCESS;
}

/*
 * How much RAM the memory core says it has.
 *
 * Port of brcmf_chip_sysmem_ramsize() (chip.c:657-676):
 *
 *     if (!brcmf_chip_iscoreup(&sysmem->pub))
 *             brcmf_chip_resetcore(&sysmem->pub, 0, 0, 0);
 *     coreinfo = read32(base + SYSMEMREGOFFS(coreinfo));
 *     nb = (coreinfo & SRCI_SRNB_MASK) >> SRCI_SRNB_SHIFT;
 *     for (idx = 0; idx < nb; idx++) {
 *             brcmf_chip_socram_banksize(sysmem, idx, &banksize);
 *             memsize += banksize;
 *     }
 *
 * with brcmf_chip_socram_banksize() (chip.c:579-591) being
 *
 *     bankidx = (SOCRAM_MEMTYPE_RAM << SOCRAM_BANKIDX_MEMTYPE_SHIFT) | idx;
 *     write32(SOCRAMREGOFFS(bankidx), bankidx);
 *     bankinfo = read32(SOCRAMREGOFFS(bankinfo));
 *     *banksize = ((bankinfo & SOCRAM_BANKINFO_SZMASK) + 1) * SZBASE;
 *
 * AND THAT PORT IS WRONG ABOUT THE BANK COUNT, WHICH COST TWO BOOTS.
 *
 * It is true that mainline's brcmf_chip_sysmem_ramsize() calls
 * brcmf_chip_socram_banksize() on a sys_mem core, and that SYSMEMREGOFFS and
 * SOCRAMREGOFFS are the same macro over the same struct (chip.c:203-204). That
 * makes the OFFSETS right -- coreinfo +0x00, bankidx +0x10, bankinfo +0x40 --
 * and the bank SIZE arithmetic right. It does not make the coreinfo FIELD
 * LAYOUT right, and mainline reads the count with SRCI_SRNB_MASK (0xf0), a
 * SOCRAM field. A sys_mem core does not have its bank count there.
 *
 * MEASURED on J414s at 0.10.0.0: coreinfo 0x08171800 from a core proven up,
 * at the address m1n1 recorded, and both the four-bit and the widened
 * five-bit reads of bits [7:4] give ZERO. Broadcom's sys_mem header puts the
 * count at bits [23:16] for a rev >= 12 core, which is what this one is, and
 * there it reads 23 -- matching m1n1's independently observed SRAM_SIZE
 * exactly. The full citation trail is on AppleBcmWifiDecodeSysMemGeometry()
 * in AppleBcmWifiCore.h.
 *
 * So this function is a port of si_sysmem_size() (siutils.c:6995-7062) for
 * everything above the bank-size arithmetic, and of
 * brcmf_chip_sysmem_ramsize() only for the shape. Two consequences beyond the
 * field decode, both of which would have been silent wrong answers rather than
 * failures: the walk starts at the first index PAST the ROM banks
 * (siutils.c:7057), and it waits 10 us between writing bankidx and reading
 * bankinfo (siutils.c:6969, :6979).
 *
 * THE RESET, AND WHY IT IS NOW GATED RATHER THAN REFUSED (0.9.0.0).
 *
 * Until 0.9.0.0 this driver refused to bring the core up at all, and the
 * caller turned that into APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_NOT_UP (22). The
 * stated reason was that fn1 of this same PCI device is the Bluetooth
 * controller -- MEASURED, PCI\VEN_14E4&DEV_5F72 at 1:0.1 with its own BAR2 --
 * running firmware out of this same die under a driver this one does not own.
 *
 * That refusal was the single thing blocking Wi-Fi on 2026-08-01, and the
 * hazard it guarded turns out not to exist in the state where it fired.
 * Bluetooth's firmware is DMA'd from host memory and never written into any
 * chip SRAM (hci_bcm4377.c:1856-1875), and its register block is reached
 * through a BAR2 window pointed at backplane 0x19000000 (hci_bcm4377.c:54,
 * :57, :2180-2181) -- while this core is at 0x18024000 with its wrapper at
 * 0x18124000 (trace_wlan.py:470). More decisively still, the bring-up is
 * authorised in one state only: the core HELD IN RESET, which executes
 * nothing, and for which the mainline sequence skips its assert-reset half
 * outright (chip.c:358-361). The full argument, the citations and the
 * alternatives that were rejected are on AppleBcmWifiPlanSysMemBringUp() in
 * AppleBcmWifiCore.h; the decision itself is that pure function, so it is
 * host-tested rather than only reasoned about.
 *
 * The refusal survives, narrowed, for the state that genuinely is unproven:
 * out of reset but not up. That is code 27, never again 22.
 *
 * Every register here is reached through the BAR0 sliding window, which is
 * the path that is already proven working on this part (it is what the EROM
 * walk uses), and every access is bounded by AppleBcmWifiPlanWindowedAccess()
 * before it is issued -- including the three wrapper writes the bring-up
 * makes, which go through the same AppleBcmWifiBackplaneWrite32() choke point
 * as everything else.
 *
 * *Detail is ALWAYS written: APPLE_BCM_WIFI_BACKPLANE_OK when the core was
 * already up and nothing was issued, and one of 26/27/28 otherwise. The
 * caller stamps whatever comes back, so a successful bring-up is recorded in
 * telemetry as loudly as a refusal.
 *
 * EVERY OTHER EXIT NAMES ITSELF TOO (0.10.0.0). The four failures after the
 * gate -- unreadable wrapper, unreadable coreinfo, a coreinfo that decodes to
 * zero banks, and a failed read inside the bank walk -- used to return a bare
 * NTSTATUS, which the caller turned into 23 RAM_SIZE_IMPLAUSIBLE. On
 * 2026-08-01 a live boot came back with exactly that and the record could not
 * say which of them had happened, or even whether a size had been produced at
 * all. They are 29/30/31/32 now, and every input and intermediate is stamped
 * into the sys_mem_* telemetry fields as it is read -- on the success path as
 * well, so a later disagreement about the derived size is a comparison rather
 * than another boot.
 */
static NTSTATUS
AppleBcmWifiDeriveSysMemRamSize(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                const struct apple_bcm_wifi_core_info *SysMem,
                                uint32_t *RamSize,
                                enum apple_bcm_wifi_backplane_detail *Detail)
{
    NTSTATUS status;
    BOOLEAN isUp = FALSE;
    ULONG ioctl = 0;
    ULONG resetCtl = 0;
    enum apple_bcm_wifi_sysmem_verdict verdict =
        APPLE_BCM_WIFI_SYSMEM_REFUSE_NOT_IN_RESET;
    ULONG coreinfo = 0;
    struct apple_bcm_wifi_sysmem_geometry geometry;
    int decoded;
    uint32_t banks;
    uint32_t index;
    uint32_t total = 0;

    RtlZeroMemory(&geometry, sizeof(geometry));

    *RamSize = 0;
    *Detail = APPLE_BCM_WIFI_BACKPLANE_OK;

    /*
     * Everything this function learns is stamped into start telemetry as it
     * learns it, INCLUDING on the success path. The addresses go in before a
     * single access is issued, so even the first refusal names the core it
     * refused and the record never depends on getting further than it got.
     */
    Context->StartTelemetry.sys_mem_base_address = SysMem->base_address;
    Context->StartTelemetry.sys_mem_wrapper_address = SysMem->wrapper_address;
    Context->StartTelemetry.ram_size_limit =
        (uint32_t)APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE;

    status = AppleBcmWifiReadCoreState(Context, SysMem->wrapper_address, &ioctl,
                                       &resetCtl);
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "cannot read the sys_mem wrapper at 0x%08lx to decide whether "
               "the memory core is up (0x%08lx)\n",
               (ULONG)SysMem->wrapper_address, status);
        *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_WRAPPER_UNREADABLE;
        return status;
    }
    Context->StartTelemetry.sys_mem_ioctl_pre = (uint32_t)ioctl;
    Context->StartTelemetry.sys_mem_reset_ctl_pre = (uint32_t)resetCtl;

    (VOID)AppleBcmWifiPlanSysMemBringUp(ioctl, resetCtl, &verdict);

    if (verdict == APPLE_BCM_WIFI_SYSMEM_REFUSE_NOT_IN_RESET) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "the sys_mem core at 0x%08lx is NOT in reset (RESET_CTL=0x%08lx) "
               "but does not read as up either (IOCTL=0x%08lx; "
               "brcmf_chip_ai_iscoreup() wants (IOCTL & (FGC|CLK)) == CLK, "
               "chip.c:272-273). A core out of reset may be serving something, "
               "and the mainline bring-up would ASSERT reset on it first "
               "(chip.c:363-375) -- on a die whose fn1 is the Bluetooth "
               "controller. Refusing; this state has never been observed on "
               "this part and is worth a register dump\n",
               (ULONG)SysMem->wrapper_address, resetCtl, ioctl);
        *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_NOT_IN_RESET;
        return STATUS_DEVICE_NOT_READY;
    }

    if (verdict == APPLE_BCM_WIFI_SYSMEM_BRING_UP) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "the sys_mem core at 0x%08lx is HELD IN RESET "
               "(RESET_CTL=0x%08lx IOCTL=0x%08lx). Bringing it up, as "
               "brcmf_chip_sysmem_ramsize() does (chip.c:661-662). A core in "
               "reset executes nothing, so this cannot disturb the Bluetooth "
               "function on fn1 whatever it is doing, and the sequence issued "
               "has no assert-reset phase at all\n",
               (ULONG)SysMem->wrapper_address, resetCtl, ioctl);

        status =
            AppleBcmWifiCoreBringUpFromReset(Context, SysMem->wrapper_address);
        if (!NT_SUCCESS(status)) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "sys_mem bring-up failed (0x%08lx); the TCM stays "
                   "unreachable\n",
                   status);
            *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BRING_UP_FAILED;
            return status;
        }

        /* Re-ask the wrapper rather than assume the writes took. This is the
         * same class of check as the CPUHALT readback in
         * AppleBcmWifiHwSetPassive(): a bring-up that silently did not happen
         * would be discovered as an external abort on the first TCM access,
         * which is the failure this whole file exists to avoid.
         *
         * The raw pair is captured for telemetry FIRST and unconditionally,
         * because the case worth reading is the one where the boolean comes
         * back false -- "still not up" is not a diagnosis, "IOCTL=0x3" or
         * "RESET_CTL=0x1" is. */
        {
            ULONG ioctlPost = 0;
            ULONG resetCtlPost = 0;

            if (NT_SUCCESS(AppleBcmWifiReadCoreState(
                    Context, SysMem->wrapper_address, &ioctlPost,
                    &resetCtlPost))) {
                Context->StartTelemetry.sys_mem_ioctl_post = (uint32_t)ioctlPost;
                Context->StartTelemetry.sys_mem_reset_ctl_post =
                    (uint32_t)resetCtlPost;
            }
        }

        status = AppleBcmWifiCoreIsUp(Context, SysMem->wrapper_address, &isUp);
        if (!NT_SUCCESS(status)) {
            *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BRING_UP_FAILED;
            return status;
        }
        if (!isUp) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "sys_mem wrapper 0x%08lx accepted the bring-up writes but "
                   "still does not read as up\n",
                   (ULONG)SysMem->wrapper_address);
            *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BRING_UP_FAILED;
            return STATUS_DEVICE_NOT_READY;
        }

        HW_LOG(DPFLTR_INFO_LEVEL,
               "sys_mem core at 0x%08lx is up after bring-up\n",
               (ULONG)SysMem->wrapper_address);
        *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BROUGHT_UP;
    } else {
        HW_LOG(DPFLTR_INFO_LEVEL,
               "sys_mem core at 0x%08lx was already up (RESET_CTL=0x%08lx "
               "IOCTL=0x%08lx); no wrapper write issued\n",
               (ULONG)SysMem->wrapper_address, resetCtl, ioctl);
        /* Nothing was issued, so the post state IS the pre state. Copying it
         * rather than leaving zeros keeps "the wrapper the bank walk ran
         * against" readable from one pair of fields in every case. */
        Context->StartTelemetry.sys_mem_ioctl_post = (uint32_t)ioctl;
        Context->StartTelemetry.sys_mem_reset_ctl_post = (uint32_t)resetCtl;
    }

    status = AppleBcmWifiBackplaneRead32(
        Context, SysMem->base_address + APPLE_BCM_WIFI_SYSMEM_COREINFO,
        &coreinfo);
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "the sys_mem core at 0x%08lx is up but its coreinfo at +0x%02x "
               "could not be read (0x%08lx)\n",
               (ULONG)SysMem->base_address, APPLE_BCM_WIFI_SYSMEM_COREINFO,
               status);
        *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_COREINFO_UNREADABLE;
        return status;
    }
    Context->StartTelemetry.sys_mem_coreinfo = (uint32_t)coreinfo;

    /*
     * si_sysmem_size() rejects an all-ones coreinfo by name before it decodes
     * anything (siutils.c:7039-7042). Worth keeping: 0xffffffff decodes to a
     * large, plausible-looking bank count, and every bank would then read
     * 0xffffffff too and sum to a large, plausible-looking size.
     */
    if (coreinfo == MAXULONG) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "sys_mem coreinfo at 0x%08lx reads all ones; the register block "
               "is not being decoded at that address\n",
               (ULONG)SysMem->base_address);
        *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_COUNT_INVALID;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    decoded = AppleBcmWifiDecodeSysMemGeometry(
        (uint32_t)coreinfo, SysMem->revision, &geometry);

    /* Every candidate reading is stamped whether the decode succeeded or not:
     * a refusal that does not carry its inputs costs a boot. */
    Context->StartTelemetry.sys_mem_core_revision = SysMem->revision;
    Context->StartTelemetry.sys_mem_bank_count = geometry.sram_banks;
    Context->StartTelemetry.sys_mem_rom_bank_count = geometry.rom_banks;
    Context->StartTelemetry.sys_mem_first_bank_index = geometry.first_sram_bank;
    Context->StartTelemetry.sys_mem_bank_count_legacy =
        geometry.legacy_sram_banks;
    Context->StartTelemetry.sys_mem_rom_bank_count_legacy =
        geometry.legacy_rom_banks;
    Context->StartTelemetry.sys_mem_bank_count_mainline =
        geometry.socram_sram_banks;

    if (!decoded) {
        if (geometry.sram_banks == 0) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "sys_mem coreinfo 0x%08lx (core rev %lu, %s layout) decodes "
                   "to ZERO SRAM banks. Legacy fields give %lu SRAM / %lu ROM; "
                   "brcmfmac's SOCRAM field gives %lu. One of those is the "
                   "right layout for this core and none of them is being "
                   "believed -- see AppleBcmWifiDecodeSysMemGeometry()\n",
                   coreinfo, (ULONG)SysMem->revision,
                   geometry.used_new_layout ? "rev>=12" : "legacy",
                   (ULONG)geometry.legacy_sram_banks,
                   (ULONG)geometry.legacy_rom_banks,
                   (ULONG)geometry.socram_sram_banks);
            *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_COUNT_INVALID;
        } else {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "sys_mem coreinfo 0x%08lx decodes to %lu SRAM banks after "
                   "%lu ROM banks, so the walk would run past bank index "
                   "0x%02x -- where bit 7 stops being an index and starts "
                   "selecting ROM (sbsysmem.h:164). Refusing\n",
                   coreinfo, (ULONG)geometry.sram_banks,
                   (ULONG)geometry.rom_banks,
                   APPLE_BCM_WIFI_SYSMEM_MAX_BANK_INDEX);
            *Detail =
                APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_INDEX_OUT_OF_RANGE;
        }
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    banks = geometry.sram_banks;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "sys_mem core rev %lu coreinfo 0x%08lx -> %lu SRAM banks starting "
           "at index %lu, after %lu ROM banks (%s layout; brcmfmac's SOCRAM "
           "field would have said %lu)\n",
           (ULONG)SysMem->revision, coreinfo, (ULONG)banks,
           (ULONG)geometry.first_sram_bank, (ULONG)geometry.rom_banks,
           geometry.used_new_layout ? "rev>=12" : "legacy",
           (ULONG)geometry.socram_sram_banks);

    for (index = 0; index < banks; index++) {
        ULONG bankinfo = 0;
        uint32_t banksize;
        uint32_t bankIndex = geometry.first_sram_bank + index;

        /* sysmem_banksize() writes the bank index BARE -- no memtype field
         * (siutils.c:6976-6978). SOCRAM's `(MEMTYPE_RAM << 8) | idx` shape does
         * not apply here; the ROM/SRAM selector on a sys_mem core is bit 7,
         * and the geometry decode has already proven every index stays under
         * it. */
        status = AppleBcmWifiBackplaneWrite32(
            Context, SysMem->base_address + APPLE_BCM_WIFI_SYSMEM_BANKIDX,
            bankIndex);
        if (NT_SUCCESS(status)) {
            /* siutils.c:6969,6979-6980: SI_BANKINFO_DELAY_USEC, "Add some
             * delay before reading back bankinfo". The vendor driver does not
             * explain it and it is not optional there, so it is not optional
             * here -- a bankinfo read that races the index write returns the
             * PREVIOUS bank's size, which sums to a wrong-but-plausible total.
             * This runs at PASSIVE_LEVEL during PrepareHardware, so a 10 us
             * busy stall is free. */
            KeStallExecutionProcessor(10);
            status = AppleBcmWifiBackplaneRead32(
                Context, SysMem->base_address + APPLE_BCM_WIFI_SYSMEM_BANKINFO,
                &bankinfo);
        }
        if (!NT_SUCCESS(status)) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "sys_mem SRAM bank %lu of %lu (bank index %lu) could not be "
                   "read (0x%08lx); the running total so far is 0x%lx bytes\n",
                   (ULONG)index, (ULONG)banks, (ULONG)bankIndex, status,
                   (ULONG)total);
            *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_READ_FAILED;
            return status;
        }

        /* The first eight raw words are kept verbatim, starting at
         * first_sram_bank: a uniform bank array, a misplaced ROM/SRAM boundary
         * and a register that is not answering all look identical once
         * summed. */
        switch (index) {
        case 0:
            Context->StartTelemetry.sys_mem_bankinfo0 = (uint32_t)bankinfo;
            break;
        case 1:
            Context->StartTelemetry.sys_mem_bankinfo1 = (uint32_t)bankinfo;
            break;
        case 2:
            Context->StartTelemetry.sys_mem_bankinfo2 = (uint32_t)bankinfo;
            break;
        case 3:
            Context->StartTelemetry.sys_mem_bankinfo3 = (uint32_t)bankinfo;
            break;
        case 4:
            Context->StartTelemetry.sys_mem_bankinfo4 = (uint32_t)bankinfo;
            break;
        case 5:
            Context->StartTelemetry.sys_mem_bankinfo5 = (uint32_t)bankinfo;
            break;
        case 6:
            Context->StartTelemetry.sys_mem_bankinfo6 = (uint32_t)bankinfo;
            break;
        case 7:
            Context->StartTelemetry.sys_mem_bankinfo7 = (uint32_t)bankinfo;
            break;
        default:
            break;
        }

        banksize = AppleBcmWifiSysMemBankSize((uint32_t)bankinfo);
        /* The geometry decode capped the last index at 0x7f, so at most 128
         * banks of at most 1 MiB: 128 MiB, which cannot overflow. The
         * assertion is written out anyway because a silently wrapped size
         * would re-create exactly the class of bug being fixed. */
        if (banksize > MAXULONG - total) {
            *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_READ_FAILED;
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        total += banksize;
        Context->StartTelemetry.sys_mem_banks_read = index + 1u;
        Context->StartTelemetry.sys_mem_bank_total = total;
        HW_LOG(DPFLTR_INFO_LEVEL,
               "sys_mem SRAM bank %lu (index %lu): bankinfo=0x%08lx -> 0x%lx "
               "bytes\n",
               (ULONG)index, (ULONG)bankIndex, bankinfo, (ULONG)banksize);
    }

    *RamSize = total;
    Context->StartTelemetry.ram_size_derived = total;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleBcmWifiCoreReset(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                      uint32_t WrapperBase, ULONG PreReset,
                                      ULONG Reset, ULONG PostReset);

/*
 * Port of brcmf_chip_tcm_ramsize() for ARM CR4 (0x83e) parts such as BCM4378,
 * which integrate TCM directly in the CR4 core instead of a separate
 * BCMA_CORE_SYS_MEM (0x849) core.
 */
static NTSTATUS
AppleBcmWifiDeriveCr4TcmRamSize(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                const struct apple_bcm_wifi_core_info *ArmCore,
                                uint32_t *RamSize,
                                enum apple_bcm_wifi_backplane_detail *Detail)
{
    NTSTATUS status;
    ULONG ioctl = 0;
    ULONG resetCtl = 0;
    ULONG corecap = 0;
    uint32_t banks;
    uint32_t index;
    uint32_t total = 0;

    *RamSize = 0;
    *Detail = APPLE_BCM_WIFI_BACKPLANE_OK;

    Context->StartTelemetry.sys_mem_base_address = ArmCore->base_address;
    Context->StartTelemetry.sys_mem_wrapper_address = ArmCore->wrapper_address;
    Context->StartTelemetry.sys_mem_core_revision = ArmCore->revision;
    Context->StartTelemetry.ram_size_limit =
        (uint32_t)APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE;

    status = AppleBcmWifiReadCoreState(Context, ArmCore->wrapper_address,
                                       &ioctl, &resetCtl);
    if (!NT_SUCCESS(status)) {
        *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_WRAPPER_UNREADABLE;
        return status;
    }
    Context->StartTelemetry.sys_mem_ioctl_pre = (uint32_t)ioctl;
    Context->StartTelemetry.sys_mem_reset_ctl_pre = (uint32_t)resetCtl;

    if ((resetCtl & APPLE_BCM_WIFI_AI_RESET) != 0u ||
        (ioctl & (APPLE_BCM_WIFI_AI_IOCTL_FGC | APPLE_BCM_WIFI_AI_IOCTL_CLK)) !=
            APPLE_BCM_WIFI_AI_IOCTL_CLK) {
        status = AppleBcmWifiCoreReset(
            Context, ArmCore->wrapper_address,
            ioctl & APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT,
            APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT,
            APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT);
        if (!NT_SUCCESS(status)) {
            *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BRING_UP_FAILED;
            return status;
        }
        (VOID)AppleBcmWifiReadCoreState(Context, ArmCore->wrapper_address,
                                        &ioctl, &resetCtl);
        Context->StartTelemetry.sys_mem_ioctl_post = (uint32_t)ioctl;
        Context->StartTelemetry.sys_mem_reset_ctl_post = (uint32_t)resetCtl;
    }

    status = AppleBcmWifiBackplaneRead32(
        Context, ArmCore->base_address + APPLE_BCM_WIFI_ARMCR4_CAP, &corecap);
    if (!NT_SUCCESS(status)) {
        *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_COREINFO_UNREADABLE;
        return status;
    }
    Context->StartTelemetry.sys_mem_coreinfo = (uint32_t)corecap;
    if (corecap == 0xffffffffu) {
        *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_COREINFO_UNREADABLE;
        return STATUS_DEVICE_NOT_READY;
    }

    banks = ((uint32_t)(corecap & APPLE_BCM_WIFI_ARMCR4_TCBANB_MASK) >>
             APPLE_BCM_WIFI_ARMCR4_TCBANB_SHIFT) +
            ((uint32_t)(corecap & APPLE_BCM_WIFI_ARMCR4_TCBBNB_MASK) >>
             APPLE_BCM_WIFI_ARMCR4_TCBBNB_SHIFT);
    Context->StartTelemetry.sys_mem_bank_count = banks;
    if (banks == 0u || banks > 32u) {
        *Detail = APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMPLAUSIBLE;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (index = 0; index < banks; index++) {
        ULONG bankinfo = 0;
        uint32_t blksize;
        uint32_t banksize;

        status = AppleBcmWifiBackplaneWrite32(
            Context, ArmCore->base_address + APPLE_BCM_WIFI_ARMCR4_BANKIDX,
            index);
        if (!NT_SUCCESS(status)) {
            *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_READ_FAILED;
            return status;
        }
        status = AppleBcmWifiBackplaneRead32(
            Context, ArmCore->base_address + APPLE_BCM_WIFI_ARMCR4_BANKINFO,
            &bankinfo);
        if (!NT_SUCCESS(status)) {
            *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_READ_FAILED;
            return status;
        }
        switch (index) {
        case 0: Context->StartTelemetry.sys_mem_bankinfo0 = (uint32_t)bankinfo; break;
        case 1: Context->StartTelemetry.sys_mem_bankinfo1 = (uint32_t)bankinfo; break;
        case 2: Context->StartTelemetry.sys_mem_bankinfo2 = (uint32_t)bankinfo; break;
        case 3: Context->StartTelemetry.sys_mem_bankinfo3 = (uint32_t)bankinfo; break;
        case 4: Context->StartTelemetry.sys_mem_bankinfo4 = (uint32_t)bankinfo; break;
        case 5: Context->StartTelemetry.sys_mem_bankinfo5 = (uint32_t)bankinfo; break;
        case 6: Context->StartTelemetry.sys_mem_bankinfo6 = (uint32_t)bankinfo; break;
        case 7: Context->StartTelemetry.sys_mem_bankinfo7 = (uint32_t)bankinfo; break;
        default: break;
        }
        blksize = (bankinfo & APPLE_BCM_WIFI_ARMCR4_BLK_1K_MASK)
                      ? APPLE_BCM_WIFI_ARMCR4_BSZ_MULT_1K
                      : APPLE_BCM_WIFI_ARMCR4_BSZ_MULT;
        banksize = (((uint32_t)bankinfo & APPLE_BCM_WIFI_ARMCR4_BSZ_MASK) + 1u) *
                   blksize;
        if (banksize > MAXULONG - total) {
            *Detail = APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_READ_FAILED;
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        total += banksize;
        Context->StartTelemetry.sys_mem_banks_read = index + 1u;
        Context->StartTelemetry.sys_mem_bank_total = total;
    }

    *RamSize = total;
    Context->StartTelemetry.ram_size_derived = total;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "ARM CR4 TCM size derived from %lu banks: 0x%lx bytes (corecap=0x%08lx)\n",
           (ULONG)banks, (ULONG)total, corecap);
    return STATUS_SUCCESS;
}

/*
 * The fixed BAR0 sub-window at +0x3000.
 *
 * This was previously described here as an unverified project claim, on the
 * grounds that brcmfmac defines only +0x1000 (wrapbase DMP) and +0x2000
 * (PCIe enum). That reasoning was wrong: brcmfmac's silence is not evidence
 * about an Apple-specific part, and a hardware-derived source for THIS part
 * was already cited elsewhere in this file.
 *
 * m1n1's WLAN tracer decodes BAR0 accesses by sub-window
 * (trace_wlan.py:547-560, WLANTracer.bar0_rw):
 *
 *     0x0000..0x0fff -> cfg 0x80 (BAR0_WINDOW)      <- the dynamic window
 *     0x1000..0x1fff -> cfg 0x70 (BAR0_WIN_1000)
 *     0x2000..0x2fff -> "pcie2"                     <- FIXED
 *     0x3000..0x3fff -> "cc"                        <- FIXED
 *     0x4000..0x4fff -> cfg 0x74 (BAR0_WIN_4000)
 *     0x5000..0x5fff -> cfg 0x78 (BAR0_WIN_5000)
 *
 * That map was written by observing macOS's own driver on this silicon, so
 * on BCM4388 the +0x2000 PCIe2 and +0x3000 ChipCommon apertures are fixed
 * and real, and the corresponding cfg 0x70/0x74/0x78 windows are the same
 * ones hci_bcm4377 programs on the Bluetooth function.
 *
 * The windowed read at SI_ENUM_BASE remains the primary path (it is what
 * brcmfmac does and what this project's own OTP capture confirmed on the
 * live machine). The fixed read is now used as a genuine SECOND OPINION:
 * if the dynamic window is not doing what it is supposed to, the fixed
 * aperture still answers, and the disagreement identifies the window rather
 * than leaving the driver to guess.
 *
 * Returns TRUE and sets *FixedChipId when the fixed aperture is inside BAR0.
 */
static BOOLEAN
AppleBcmWifiReadFixedChipCommonId(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  PULONG FixedChipId)
{
    /* Subtraction form, for the reason spelled out on
     * Pcie2LatchedAccessOk(). The operands here are compile-time constants,
     * so this one could not wrap in practice; it is written this way so the
     * shape that CAN wrap does not survive anywhere in the file to be copied
     * from. */
    const ULONG offset = APPLE_BCM_WIFI_PHYS_BAR0_CHIPCOMMON_OFFSET +
                         APPLE_BCM_WIFI_CC_CHIPID;

    if (Context->Bar0 == NULL || Context->Bar0Length < sizeof(ULONG) ||
        offset > Context->Bar0Length - sizeof(ULONG))
        return FALSE;
    *FixedChipId = HwRead32(Context, Context->Bar0,
                            APPLE_BCM_WIFI_PHYS_BAR0_CHIPCOMMON_OFFSET +
                                APPLE_BCM_WIFI_CC_CHIPID);
    return TRUE;
}

/*
 * A ChipCommon register through the FIXED BAR0 +0x3000 aperture.
 *
 * THE RULE THIS EXISTS TO ENFORCE, learned the hard way in 0.20.0.0:
 *
 *     ON THIS PLATFORM EVERY BAR READ IS FALLIBLE, INCLUDING THE ONES ADDED
 *     TO DIAGNOSE FALLIBLE BAR READS. Diagnostics must be at least as
 *     defensive as the code they observe.
 *
 * BAR0 has three regions and they are NOT equally safe:
 *
 *   +0x0000..0x0fff  the DYNAMIC window (config 0x80). MEASURED DEAD in the
 *                    post-failure state -- "only BAR0's fixed +0x3000
 *                    aperture ever answers; the windowed page never does,
 *                    regardless of 0x80". Reading it is what bugchecked
 *                    0.20.0.0 at FAR 0x5c20f0408.
 *   +0x2000..0x2fff  FIXED PCIe2 core. Answered in every observed state.
 *   +0x3000..0x3fff  FIXED ChipCommon. Answered in every observed state,
 *                    including while BAR2 was entirely dead.
 *
 * So post-failure diagnostics may use the two FIXED apertures and nothing
 * else. The windowed page is fine during bring-up -- the EROM walk, chip ID
 * and sys_mem bank reads all go through it and all succeed -- but it must
 * never be touched once the device may be in an unknown state.
 */
static BOOLEAN
AppleBcmWifiHwFixedChipCommonRead32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                    ULONG ChipCommonOffset, PULONG Value)
{
    const ULONG offset =
        APPLE_BCM_WIFI_PHYS_BAR0_CHIPCOMMON_OFFSET + ChipCommonOffset;

    if (Context->Bar0 == NULL || Context->Bar0Length < sizeof(ULONG) ||
        offset > Context->Bar0Length - sizeof(ULONG))
        return FALSE;
    *Value = HwRead32(Context, Context->Bar0, offset);
    return TRUE;
}

/*
 * Record which of AppleBcmWifiHwIdentify()'s many refusals actually fired, so
 * the published record names it instead of collapsing seven causes into one
 * 0xC0000182.
 *
 * The two window codes are STICKY against coarser ones. When
 * AppleBcmWifiWindowedPrepare() refuses, its caller still fails and would
 * stamp its own, less useful code on the way out (CHIPID_READ, EROMPTR_READ,
 * EROM_READ, ...) -- and "the chipid read failed" is a much worse answer than
 * "config 0x80 would not read back, so no access was issued". The proximate
 * cause wins; an explicit reset to OK, and a later window refusal, still take
 * effect.
 */
static VOID
AppleBcmWifiSetBackplaneDetail(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               enum apple_bcm_wifi_backplane_detail Detail)
{
    uint32_t current = Context->StartTelemetry.backplane_detail;
    BOOLEAN currentIsWindow =
        current == (uint32_t)APPLE_BCM_WIFI_BACKPLANE_WINDOW_READBACK ||
        current == (uint32_t)APPLE_BCM_WIFI_BACKPLANE_WINDOW_OUT_OF_RANGE;
    BOOLEAN incomingIsWindow =
        Detail == APPLE_BCM_WIFI_BACKPLANE_WINDOW_READBACK ||
        Detail == APPLE_BCM_WIFI_BACKPLANE_WINDOW_OUT_OF_RANGE;

    if (currentIsWindow && !incomingIsWindow &&
        Detail != APPLE_BCM_WIFI_BACKPLANE_OK)
        return;
    Context->StartTelemetry.backplane_detail = (uint32_t)Detail;
}

/*
 * ==========================================================================
 * THE EROM'S ADDRESS DESCRIPTORS, RECORDED. NO BUS TRANSACTION.
 * ==========================================================================
 *
 * Called immediately after AppleBcmWifiEromWalk() returns, on a
 * Context->Erom that is already fully populated in host memory. Every value
 * this writes comes out of that structure; nothing here touches BAR0, BAR2,
 * config space or a window register. It therefore runs unconditionally on
 * every start, including the default all-knobs-off refusal, which is the
 * entire point -- the answer to "where is the firmware RAM on the backplane"
 * arrives without anybody arming anything.
 *
 * The containment test against RamBase is deliberately NOT here. RamBase and
 * RamSize are derived later, from the sys_mem core's bank registers, and
 * asking the question before the answer exists would record a permanent 0
 * that looks like a refutation. It is asked at the aperture-decision point
 * instead, where all three inputs are known.
 */
static VOID
AppleBcmWifiHwRecordEromRegions(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    struct apple_bcm_wifi_erom_region largest;
    size_t index;
    size_t sysmem = 0;

    Context->StartTelemetry.erom_region_count =
        (uint32_t)Context->Erom.region_count;
    Context->StartTelemetry.erom_regions_truncated =
        Context->Erom.regions_truncated ? 1u : 0u;

    /* Pairs, flat: 2*k is the address descriptor and 2*k+1 the size
     * descriptor. The bound is on the PAIR, not on the element, so a half
     * pair can never be written -- a decoder reading index 2*k+1 must always
     * be reading a size descriptor and not the next region's address. */
    for (index = 0;
         index < Context->Erom.region_count &&
         (sysmem * 2u + 1u) <
             RTL_NUMBER_OF(Context->StartTelemetry.erom_sysmem_regions);
         index++) {
        const struct apple_bcm_wifi_erom_region *region =
            &Context->Erom.regions[index];

        if (region->core_id != APPLE_BCM_WIFI_CORE_ID_SYS_MEM)
            continue;
        Context->StartTelemetry.erom_sysmem_regions[sysmem * 2u] =
            region->address_descriptor;
        Context->StartTelemetry.erom_sysmem_regions[sysmem * 2u + 1u] =
            region->size_descriptor;
        sysmem++;
    }
    Context->StartTelemetry.erom_sysmem_region_count = (uint32_t)sysmem;

    if (AppleBcmWifiEromLargestSlaveRegion(&Context->Erom, &largest)) {
        Context->StartTelemetry.erom_largest_slave_found = 1u;
        Context->StartTelemetry.erom_largest_slave_base = largest.base;
        Context->StartTelemetry.erom_largest_slave_size = largest.size;
        Context->StartTelemetry.erom_largest_slave_core =
            (uint32_t)largest.core_id;
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "EROM address descriptors: %Iu region(s), %Iu of them on the "
               "sys_mem core. The largest NON-REGISTER slave region is "
               "backplane [0x%08lx,0x%08lx) (0x%lx bytes) on core 0x%03x. "
               "This is the chip's own description of its address map and it "
               "cost no bus transaction to obtain\n",
               Context->Erom.region_count, sysmem, largest.base,
               largest.base + largest.size, largest.size,
               (unsigned)largest.core_id);
    } else {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "EROM address descriptors: %Iu region(s), %Iu of them on the "
               "sys_mem core, and NOT ONE non-register slave region among "
               "them. Either this part does not enumerate its RAM aperture, "
               "or the %u-word EROM snapshot ended before it (exhausted=%d). "
               "The raw sys_mem descriptors are in the record either way\n",
               Context->Erom.region_count, sysmem,
               APPLE_BCM_WIFI_EROM_MAX_WORDS, Context->Erom.words_exhausted);
    }
}

NTSTATUS
AppleBcmWifiHwIdentify(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    uint32_t *eromWords;
    ULONG chipCommonId = 0;
    ULONG eromPointer = 0;
    NTSTATUS status;

    /*
     * Read the cross-restart breadcrumb FIRST, before any MMIO, because this
     * function is where the sizing quirk's damage lands and it lands one
     * start LATE. A record showing prior_run = 1 with identify failing is the
     * quirk, not a new defect -- and if identify aborts outright, the value
     * is still in the Parameters key for the next start to find.
     */
    Context->StartTelemetry.firmware_sizing_quirk_prior_run =
        AppleBcmWifiHwReadParameterUlong(APPLE_BCM_WIFI_REG_SIZING_QUIRK_RAN,
                                         0u);
    if (Context->StartTelemetry.firmware_sizing_quirk_prior_run != 0)
        HW_LOG(DPFLTR_WARNING_LEVEL, "%s",
               "the TCM aperture sizing quirk ran during a PREVIOUS device "
               "start. If the windowed BAR0 reads below abort, that is the "
               "cause and it is not a new bug\n");

    RtlZeroMemory(hw, sizeof(*hw));
    /*
     * Both TCM routes start UNSELECTED at every identify, not only at the
     * first. PnP retries a failed start, and a route carried over from a
     * previous attempt would be a proof about a device state that no longer
     * exists. RtlZeroMemory above already made TcmBackend NONE; this is the
     * statement of intent, and the base is read here so it appears in the
     * record even on a start that never reaches the download.
     */
    hw->TcmBackend = (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_NONE;
    hw->TcmBackplaneProven = FALSE;
    hw->TcmBackplaneBase =
        AppleBcmWifiHwReadParameterUlong(APPLE_BCM_WIFI_REG_BACKPLANE_BASE, 0u);
    Context->StartTelemetry.tcm_backplane_base = (uint32_t)hw->TcmBackplaneBase;
    Context->StartTelemetry.tcm_backend = (uint32_t)hw->TcmBackend;
    KeInitializeEvent(&hw->IoctlComplete, NotificationEvent, FALSE);
    KeInitializeEvent(&hw->EapolTxIdle, NotificationEvent, TRUE);
    KeInitializeSpinLock(&hw->SubmitLock);
    KeInitializeMutex(&hw->SubmitMutex, 0);
    KeInitializeMutex(&hw->IoctlMutex, 0);
    AppleBcmWifiSetBackplaneDetail(Context, APPLE_BCM_WIFI_BACKPLANE_OK);
    Context->StartTelemetry.erom_core_count = 0;
    Context->StartTelemetry.erom_pointer = 0;

    /* chipid at SI_ENUM_BASE + 0, through the dynamic window. */
    status = AppleBcmWifiBackplaneRead32(
        Context, APPLE_BCM_WIFI_SI_ENUM_BASE + APPLE_BCM_WIFI_CC_CHIPID,
        &chipCommonId);
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "cannot read ChipCommon chipid at backplane 0x%08x (0x%08lx)\n",
               APPLE_BCM_WIFI_SI_ENUM_BASE, status);
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_CHIPID_READ);
        return status;
    }

    /*
     * Second opinion from the fixed BAR0+0x3000 ChipCommon aperture that
     * m1n1 observed on this part. If the windowed read did not identify a
     * BCM4388 but the fixed one does, the dynamic window is the problem and
     * the driver says so by name rather than reporting a generic
     * "not a BCM4388".
     */
    {
        ULONG fixedChipId = 0;
        BOOLEAN haveFixed =
            AppleBcmWifiReadFixedChipCommonId(Context, &fixedChipId);
        char fixedLetter = 0;

        if (haveFixed && fixedChipId == chipCommonId) {
            HW_LOG(DPFLTR_INFO_LEVEL,
                   "chipid 0x%08lx agrees between the dynamic window at "
                   "SI_ENUM_BASE and the fixed BAR0+0x3000 aperture "
                   "(trace_wlan.py:553)\n",
                   chipCommonId);
        } else if (haveFixed) {
            HW_LOG(DPFLTR_WARNING_LEVEL,
                   "chipid disagrees: windowed SI_ENUM_BASE reads 0x%08lx, "
                   "fixed BAR0+0x3000 reads 0x%08lx (%lu window readback "
                   "mismatch(es) so far)\n",
                   chipCommonId, fixedChipId, hw->WindowReadbackMismatches);
            if (!AppleBcmWifiWifiRevisionLetter(chipCommonId, &fixedLetter) &&
                AppleBcmWifiWifiRevisionLetter(fixedChipId, &fixedLetter)) {
                HW_LOG(DPFLTR_WARNING_LEVEL,
                       "...and only the FIXED aperture identifies a BCM4388, "
                       "so the config-0x80 window is not selecting "
                       "SI_ENUM_BASE. Using the fixed read for identity; the "
                       "EROM below will confirm or refute the window\n");
                chipCommonId = fixedChipId;
            }
        }
    }

    Context->ChipCommonId = chipCommonId;
    Context->StartTelemetry.chip_revision =
        (chipCommonId >> 16) & 0xfu; /* CID_REV_MASK/CID_REV_SHIFT, chip.c */
    if (!AppleBcmWifiWifiRevisionLetter(chipCommonId,
                                        &Context->ChipRevisionLetter)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "ChipCommon ID 0x%08lx does not identify a BCM4378, BCM4387 "
               "or BCM4388 (chip field 0x%04lx)\n",
               chipCommonId, chipCommonId & 0xffffu);
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_CHIPID_NOT_4388);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    HW_LOG(DPFLTR_INFO_LEVEL, "ChipCommon ID 0x%08lx -> BCM%04lx%c0\n",
           chipCommonId, chipCommonId & 0xffffu, Context->ChipRevisionLetter);

    status = AppleBcmWifiBackplaneRead32(
        Context, APPLE_BCM_WIFI_SI_ENUM_BASE + APPLE_BCM_WIFI_CC_EROMPTR,
        &eromPointer);
    if (!NT_SUCCESS(status)) {
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_EROMPTR_READ);
        return status;
    }
    Context->StartTelemetry.erom_pointer = eromPointer;
    HW_LOG(DPFLTR_INFO_LEVEL, "EROMPTR = 0x%08lx\n", eromPointer);
    if (eromPointer == 0 || eromPointer == 0xffffffffu) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "EROMPTR 0x%08lx is not a usable backplane address\n",
               eromPointer);
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_EROMPTR_INVALID);
        return STATUS_DEVICE_DATA_ERROR;
    }

    eromWords = (uint32_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)APPLE_BCM_WIFI_EROM_MAX_WORDS * sizeof(uint32_t),
        APPLE_BCM_WIFI_POOL_TAG);
    if (eromWords == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    status = AppleBcmWifiReadBackplaneWords(Context, eromPointer, eromWords,
                                            APPLE_BCM_WIFI_EROM_MAX_WORDS);
    if (NT_SUCCESS(status)) {
        /*
         * A walk that stops early is DIAGNOSED, not fatal. brcmfmac discards
         * brcmf_chip_dmp_erom_scan()'s return value entirely (chip.c:1043)
         * and lets brcmf_chip_cores_check() judge the cores it produced; the
         * same division of labour applies here, so an EROM that is longer
         * than the snapshot still boots as long as every core the bring-up
         * needs was inside it.
         */
        (VOID)AppleBcmWifiEromWalk(eromWords, APPLE_BCM_WIFI_EROM_MAX_WORDS,
                                   &Context->Erom);
    }
    ExFreePoolWithTag(eromWords, APPLE_BCM_WIFI_POOL_TAG);
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "cannot read the EROM at backplane 0x%08lx (0x%08lx)\n",
               eromPointer, status);
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_EROM_READ);
        return status;
    }

    Context->StartTelemetry.erom_core_count =
        (uint32_t)Context->Erom.core_count;
    AppleBcmWifiHwRecordEromRegions(Context);
    HW_LOG(DPFLTR_INFO_LEVEL,
           "EROM walk at 0x%08lx found %Iu core(s) in %Iu of %u words "
           "(truncated=%d exhausted=%d malformed=%d)\n",
           eromPointer, Context->Erom.core_count, Context->Erom.words_used,
           APPLE_BCM_WIFI_EROM_MAX_WORDS, Context->Erom.truncated,
           Context->Erom.words_exhausted, Context->Erom.malformed);
    if (Context->Erom.words_exhausted)
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "the EROM ran past the %u-word snapshot without an "
               "end-of-table descriptor; raise "
               "APPLE_BCM_WIFI_EROM_MAX_WORDS if a needed core is missing "
               "below\n",
               APPLE_BCM_WIFI_EROM_MAX_WORDS);
    if (Context->Erom.truncated)
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "the EROM held more than %u components; raise "
               "APPLE_BCM_WIFI_EROM_MAX_CORES if a needed core is missing "
               "below\n",
               APPLE_BCM_WIFI_EROM_MAX_CORES);
    if (Context->Erom.core_count == 0) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "the EROM at 0x%08lx contains no components at all. Either "
               "eromptr is not an EROM on this part, or the config-0x80 "
               "backplane window is not selecting it (%lu readback "
               "mismatch(es))\n",
               eromPointer, hw->WindowReadbackMismatches);
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_EROM_EMPTY);
        return STATUS_DEVICE_DATA_ERROR;
    }

    /* Locate the cores the bring-up actually needs. */
    if (!AppleBcmWifiEromFindCore(&Context->Erom,
                                  APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON,
                                  &hw->ChipCommon)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "EROM has no ChipCommon (0x%03x) core among its %Iu "
               "components\n",
               APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON, Context->Erom.core_count);
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_NO_CHIPCOMMON);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * THE WINDOW'S REAL PROOF. The EROM was read through the config-0x80
     * window; it says where ChipCommon lives; ChipCommon is architecturally
     * at SI_ENUM_BASE and m1n1 observed it there on this exact part
     * (trace_wlan.py:463). If those disagree, the window is not selecting
     * what the driver asked for and everything downstream -- the ARM wrapper
     * address, the PCIe2 mailbox page, the D11 wrappers -- would be written
     * to the wrong place. That is worth failing closed on; a config-space
     * readback is not.
     */
    if (hw->ChipCommon.base_address != APPLE_BCM_WIFI_SI_ENUM_BASE) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "the EROM places ChipCommon at 0x%08lx, not SI_ENUM_BASE "
               "0x%08x. The backplane window is not selecting what was "
               "requested (%lu readback mismatch(es)); refusing to program "
               "core wrappers derived from this table\n",
               (ULONG)hw->ChipCommon.base_address, APPLE_BCM_WIFI_SI_ENUM_BASE,
               hw->WindowReadbackMismatches);
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_CHIPCOMMON_BASE_MISMATCH);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    if (!AppleBcmWifiEromFindCore(&Context->Erom,
                                  APPLE_BCM_WIFI_CORE_ID_PCIE2, &hw->Pcie2)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "EROM has no PCIe2 (0x%03x) core among its %Iu components; "
               "there is no mailbox or doorbell page to use\n",
               APPLE_BCM_WIFI_CORE_ID_PCIE2, Context->Erom.core_count);
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_NO_PCIE2);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * The ARM core: CA7 for BCM4388 (m1n1's 4388 map lists arm_ca7 0x847 rev
     * 11 at 0x18020000, trace_wlan.py:465). CR4 is accepted too, because
     * brcmf_chip_set_active() dispatches on whichever is present
     * (chip.c:1412-1417) and hard-coding CA7 would silently mis-handle a part
     * that shipped with CR4.
     */
    if (AppleBcmWifiEromFindCore(&Context->Erom,
                                 APPLE_BCM_WIFI_CORE_ID_ARM_CA7,
                                 &hw->ArmCore)) {
        hw->ArmIsCa7 = TRUE;
    } else if (AppleBcmWifiEromFindCore(&Context->Erom,
                                        APPLE_BCM_WIFI_CORE_ID_ARM_CR4,
                                        &hw->ArmCore)) {
        hw->ArmIsCa7 = FALSE;
    } else {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "EROM has neither an ARM CA7 (0x847) nor an ARM CR4 (0x83e) "
               "core among its %Iu components; firmware cannot be started\n",
               Context->Erom.core_count);
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_NO_ARM);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * The memory core. 0x849 (BCMA_CORE_SYS_MEM) is what BCM4388 actually has;
     * see the note on APPLE_BCM_WIFI_CORE_ID_SYS_MEM for why the older 0x80e
     * ("sysmem") constant was wrong.
     *
     * Its absence USED to be a mere warning, on the grounds that the RAM
     * window came from constants anyway. It is now fatal, because the RAM
     * SIZE is derived from this core's own bank registers and there is no
     * other source for it -- brcmf_chip_get_raminfo() is in exactly the same
     * position and returns -ENOMEM (chip.c:785-789). Guessing the size is
     * what put an MMIO read outside the silicon's decode on 2026-07-31.
     */
    hw->SysMemPresent = (BOOLEAN)AppleBcmWifiEromFindCore(
        &Context->Erom, APPLE_BCM_WIFI_CORE_ID_SYS_MEM, &hw->SysMem);
    if (!hw->SysMemPresent && hw->ArmIsCa7) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "no BCMA_CORE_SYS_MEM (0x%03x) in the EROM; m1n1's "
               "hardware-derived BCM4388 map says it should be at 0x18024000 "
               "(trace_wlan.py:470). Without it the RAM size cannot be "
               "derived, and brcmf_chip_get_raminfo() returns -ENOMEM in the "
               "same position (chip.c:785-789)\n",
               APPLE_BCM_WIFI_CORE_ID_SYS_MEM);
    }
    (VOID)AppleBcmWifiEromFindCore(&Context->Erom,
                                   APPLE_BCM_WIFI_CORE_ID_GCI, &hw->Gci);

    /*
     * Select the PCIe2 register layout from the LIVE core revision, exactly as
     * brcmfmac does (pcie.c:2842-2846: rev >= 64 => the 64-bit set). This is
     * derived, not assumed: if a part reports rev < 64 the legacy offsets are
     * used even though m1n1 observed rev 74 on the unit it traced.
     *
     * SCOPE CORRECTED 2026-08-08 (0.68.0.0): the revision selects ONLY
     * MailboxInt/MailboxMask/IntMask and the doorbell interrupt bits -- that
     * is all brcmf_reginfo_64 covers. The H2D mailboxes (the H2D doorbell and
     * the host-ready register) are chosen by the FIRMWARE'S DAR flag, not the
     * core revision: brcmf_pcie_ring_mb_ring_bell() (pcie.c:1211-1227) and
     * brcmf_pcie_hostready() (pcie.c:1065-1073) test
     * shared.flags & BRCMF_PCIE_SHARED_DAR and pick 0xA20/0xA24 or
     * 0x140/0x144 accordingly. The values set here are therefore PROVISIONAL
     * -- nothing rings them before shared-info time -- and
     * AppleBcmWifiHwReadSharedInfo() re-derives them from the DAR flag before
     * the first doorbell. A DAR-less firmware watches 0x140, and every
     * doorbell this driver used to write to 0xA20 on such a firmware landed
     * in a register nobody reads.
     */
    hw->Reg.Revision = hw->Pcie2.revision;
    hw->Reg.Is64 =
        hw->Pcie2.revision >= APPLE_BCM_WIFI_PCIE2_REV_64BIT_THRESHOLD;
    if (hw->Reg.Is64) {
        hw->Reg.IntMask = APPLE_BCM_WIFI_PCIE2_64_INTMASK;
        hw->Reg.MailboxInt = APPLE_BCM_WIFI_PCIE2_64_MAILBOXINT;
        hw->Reg.MailboxMask = APPLE_BCM_WIFI_PCIE2_64_MAILBOXMASK;
        hw->Reg.H2DMailbox0 = APPLE_BCM_WIFI_PCIE2_64_H2D_MAILBOX_0;
        hw->Reg.H2DMailbox1 = APPLE_BCM_WIFI_PCIE2_64_H2D_MAILBOX_1;
        hw->Reg.IntD2HDoorbell = APPLE_BCM_WIFI_MB_INT_64_D2H_DB;
        hw->Reg.IntFn0 = APPLE_BCM_WIFI_MB_INT_64_FN0;
    } else {
        hw->Reg.IntMask = APPLE_BCM_WIFI_PCIE2_LEGACY_INTMASK;
        hw->Reg.MailboxInt = APPLE_BCM_WIFI_PCIE2_LEGACY_MAILBOXINT;
        hw->Reg.MailboxMask = APPLE_BCM_WIFI_PCIE2_LEGACY_MAILBOXMASK;
        hw->Reg.H2DMailbox0 = APPLE_BCM_WIFI_PCIE2_LEGACY_H2D_MAILBOX_0;
        hw->Reg.H2DMailbox1 = APPLE_BCM_WIFI_PCIE2_LEGACY_H2D_MAILBOX_1;
        hw->Reg.IntD2HDoorbell = APPLE_BCM_WIFI_MB_INT_LEGACY_D2H_DB;
        hw->Reg.IntFn0 = APPLE_BCM_WIFI_MB_INT_LEGACY_FN0;
    }
    HW_LOG(DPFLTR_INFO_LEVEL,
           "PCIe2 core rev %u at 0x%08lx -> %s register layout "
           "(mailboxint=0x%03x mailboxmask=0x%03x h2d_db1=0x%03x)\n",
           hw->Pcie2.revision, (ULONG)hw->Pcie2.base_address,
           hw->Reg.Is64 ? "64-bit" : "legacy", hw->Reg.MailboxInt,
           hw->Reg.MailboxMask, hw->Reg.H2DMailbox1);

    /*
     * The firmware RAM window.
     *
     * WHAT CHANGED, AND WHY (2026-08-01).
     *
     * This used to be two constants plus a fit check against BAR2's length,
     * and both halves of that were wrong in the same way: they answered "does
     * the driver's idea of the window fit in the aperture" when the question
     * that decides whether an access is survivable is "does the SILICON back
     * this offset". On 2026-07-31 the two answers differed and the guest
     * froze -- TCM+0x4dfffc, 4.87 MiB INSIDE a 16 MiB BAR2, external abort,
     * physical reboot (boot-boot-agw-batt.log:959-971; the full register
     * evidence is quoted in AppleBcmWifiCore.c).
     *
     * So the size is now DERIVED, exactly as brcmf_chip_get_raminfo() derives
     * it for an ARM CA7 part with a sys_mem core (chip.c:775-783):
     *
     *     mem = brcmf_chip_get_core(&ci->pub, BCMA_CORE_SYS_MEM);
     *     ci->pub.ramsize = brcmf_chip_sysmem_ramsize(mem_core);
     *     ci->pub.rambase = brcmf_chip_tcm_rambase(ci);
     *
     * The BASE is doubly corroborated. CORRECTED 2026-08-08: this comment
     * used to claim the reference tcm_rambase table "has no 4388 entry at
     * all". That was true of an older mainline tree and is FALSE of the
     * authoritative Asahi reference this driver cites: chip.c:709-716 lists
     * BRCM_CC_4388_CHIP_ID in the group that returns 0x200000 -- the same
     * value m1n1's WLANBackplane4388 SRAM_BASE observed on this silicon
     * (trace_wlan.py:459). Two independent sources, same number. The derived
     * size is additionally cross-checked against m1n1's SRAM_SIZE, and a
     * disagreement is reported rather than silently resolved in either
     * direction.
     *
     * Only when all of this holds does TcmWindowProven become TRUE, and until
     * it does AppleBcmWifiPlanTcmAccess() refuses every single BAR2 access.
     */
    hw->RamBase = AppleBcmWifiRamBaseForChip(Context->ChipCommonId);
    hw->RamSize = 0;
    hw->RamSizeDerived = 0;
    hw->TcmWindowProven = FALSE;
    /*
     * Cleared at every identify, not only at the first. PnP retries a failed
     * start, and a proof carried over from a previous attempt would be a
     * proof about a device state that no longer exists -- which is exactly
     * the cross-restart shape that made the sizing quirk take three boots to
     * convict. Fail closed on every attempt.
     */
    hw->TcmDecodeProven = FALSE;

    if (hw->RamBase == 0u) {
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_CHIPID_NOT_4388);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (!hw->SysMemPresent && hw->ArmIsCa7) {
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_NO_SYS_MEM);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * The sys_mem states are attributed by the callee, because only it knows
     * which of them happened; it writes OK when the core was already up and
     * nothing was issued. The mapping here is deliberately NOT keyed on the
     * NTSTATUS -- the old code inferred "not up" from STATUS_DEVICE_NOT_READY,
     * and a bring-up that times out returns STATUS_IO_TIMEOUT, which that
     * inference would have mislabelled as an implausible RAM size.
     */
    {
        enum apple_bcm_wifi_backplane_detail sysMemDetail =
            APPLE_BCM_WIFI_BACKPLANE_OK;

        if (hw->SysMemPresent) {
            status = AppleBcmWifiDeriveSysMemRamSize(
                Context, &hw->SysMem, &hw->RamSizeDerived, &sysMemDetail);
        } else {
            status = AppleBcmWifiDeriveCr4TcmRamSize(
                Context, &hw->ArmCore, &hw->RamSizeDerived, &sysMemDetail);
        }
        if (sysMemDetail != APPLE_BCM_WIFI_BACKPLANE_OK)
            AppleBcmWifiSetBackplaneDetail(Context, sysMemDetail);
        if (!NT_SUCCESS(status)) {
            /*
             * WHITELIST, not blacklist (changed 0.10.0.0). This used to stamp
             * 23 for every callee failure except 27 and 28, which is how a
             * live boot came back saying "implausible RAM size" about a walk
             * that had never produced a size at all. The callee now names each
             * of its own failures (29/30/31/32), so the only states that still
             * fall through to 23 here are the two where it did NOT attribute:
             * OK, and 26 (brought up, then failed with no further code). A
             * code added later inherits its own name rather than 23.
             */
            if (sysMemDetail == APPLE_BCM_WIFI_BACKPLANE_OK ||
                sysMemDetail == APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BROUGHT_UP)
                AppleBcmWifiSetBackplaneDetail(
                    Context, APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMPLAUSIBLE);
            return status;
        }
    }
    Context->StartTelemetry.ram_size_derived = hw->RamSizeDerived;
    if (hw->RamSizeDerived == 0 ||
        hw->RamSizeDerived > APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "the sys_mem core reports 0x%lx bytes of RAM, which "
               "brcmf_chip_get_raminfo() would reject too (chip.c:800-808, "
               "BRCMF_CHIP_MAX_MEMSIZE = 0x%lx). %s\n",
               hw->RamSizeDerived, (ULONG)APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE,
               (hw->RamSizeDerived == 0)
                   ? "It is ZERO: the bank walk read zeros."
                   : "It is TOO LARGE: the bank decode or the register block "
                     "is wrong, not the bound -- m1n1 observed 0x2e0000 on "
                     "this part, well inside it.");
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMPLAUSIBLE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    hw->RamSize = hw->RamSizeDerived;

    {
        uint32_t priorSize =
            AppleBcmWifiRamSizePriorForChip(Context->ChipCommonId);

        if (priorSize != 0u && hw->RamSize != priorSize) {
            /*
             * Not fatal, and deliberately not "trust the constant": the
             * register read is the measurement and the constant is the prior.
             * Saying so out loud is what makes the next disagreement a
             * one-line diagnosis instead of another boot.
             */
            HW_LOG(DPFLTR_WARNING_LEVEL,
                   "the memory core reports 0x%lx bytes of RAM but the "
                   "m1n1-derived SRAM_SIZE prior for chip 0x%04lx is 0x%lx "
                   "(trace_wlan.py). Using the LIVE value: the constant is a "
                   "prior, the register is the measurement\n",
                   hw->RamSize, Context->ChipCommonId & 0xffffu,
                   (ULONG)priorSize);
        }
    }

    if (Context->Bar2Length < hw->RamBase ||
        Context->Bar2Length - hw->RamBase < hw->RamSize) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "firmware RAM window [0x%08lx,+0x%08lx) does not fit in the "
               "0x%lx-byte BAR2 aperture the PnP arbiter granted. The size is "
               "the sys_mem core's own; the base is m1n1's SRAM_BASE "
               "(trace_wlan.py:459). One of them does not apply to this unit "
               "-- refusing to guess which\n",
               hw->RamBase, hw->RamSize, Context->Bar2Length);
        AppleBcmWifiSetBackplaneDetail(Context,
                                       APPLE_BCM_WIFI_BACKPLANE_RAM_WINDOW);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    hw->TcmWindowProven = TRUE;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "firmware RAM window [0x%08lx,+0x%08lx) derived from the %s "
           "core at 0x%08lx and inside a 0x%lx-byte BAR2; TCM access is now "
           "permitted\n",
           hw->RamBase, hw->RamSize, hw->SysMemPresent ? "sys_mem" : "ARM CR4",
           (ULONG)(hw->SysMemPresent ? hw->SysMem.base_address
                                     : hw->ArmCore.base_address),
           Context->Bar2Length);

    hw->ChipIdentified = TRUE;

    /*
     * THE SIZING QUIRK'S RECEIPT, WRITTEN AT THE ONLY MOMENT IT IS EARNED.
     *
     * Getting here means the chipid read, the EROM walk, every core wrapper
     * and the sys_mem bank registers all answered through the windowed BAR0
     * page -- which is precisely the path that stopped decoding in 0.20/0.21.
     * So a start that reaches this line has PROVEN the chip survived whatever
     * the previous start did to it, and the breadcrumb may be cleared.
     *
     * Clearing it here rather than at the quirk's own call site is the whole
     * mechanism: the quirk runs later in the SAME start, so a receipt written
     * next to it would be signed before the evidence existed.
     */
    if (Context->StartTelemetry.firmware_sizing_quirk_prior_run != 0) {
        Context->StartTelemetry.sizing_quirk_survived_previous = 1u;
        AppleBcmWifiHwWriteParameterUlong(APPLE_BCM_WIFI_REG_SIZING_QUIRK_RAN,
                                          0u);
        /* The step breadcrumb is cleared with the interlock and for the same
         * reason: reaching here proves the chip answered the windowed BAR0
         * page that a quirk-damaged start cannot. Leaving it set would make
         * the NEXT start report a killing access that has been exonerated. */
        AppleBcmWifiHwWriteParameterUlong(APPLE_BCM_WIFI_REG_SIZING_QUIRK_STEP,
                                          0u);
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "the previous start ran the TCM aperture sizing quirk and this "
               "one has identified the chip through the same windowed BAR0 "
               "page that 0.20/0.21 lost -- so that run is exonerated and %ws "
               "is cleared\n",
               APPLE_BCM_WIFI_REG_SIZING_QUIRK_RAN);
    }
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Stage 2: reset and quiesce
 * ========================================================================== */

/*
 * AI/AIDMP core disable, ported from brcmf_chip_ai_coredisable()
 * (chip.c:350-382):
 *   if (RESET_CTL & RESET) goto in_reset_configure;
 *   IOCTL = prereset | FGC | CLK;  read IOCTL back;
 *   RESET_CTL = RESET;  sleep 10-20us;  spin until RESET_CTL == RESET;
 * in_reset_configure:
 *   IOCTL = reset | FGC | CLK;  read IOCTL back;
 * The register readbacks are load-bearing on real bcma hardware (they order
 * the posted write), which is why they are preserved here rather than dropped.
 */
static NTSTATUS
AppleBcmWifiCoreDisable(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                        uint32_t WrapperBase, ULONG PreReset, ULONG Reset)
{
    ULONG value = 0;
    ULONG attempt;
    NTSTATUS status;

    status = AppleBcmWifiBackplaneRead32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_RESET_CTL, &value);
    if (!NT_SUCCESS(status))
        return status;

    if ((value & APPLE_BCM_WIFI_AI_RESET) == 0) {
        status = AppleBcmWifiBackplaneWrite32(
            Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL,
            PreReset | APPLE_BCM_WIFI_AI_IOCTL_FGC |
                APPLE_BCM_WIFI_AI_IOCTL_CLK);
        if (!NT_SUCCESS(status))
            return status;
        (VOID)AppleBcmWifiBackplaneRead32(
            Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL, &value);

        status = AppleBcmWifiBackplaneWrite32(
            Context, WrapperBase + APPLE_BCM_WIFI_AI_RESET_CTL,
            APPLE_BCM_WIFI_AI_RESET);
        if (!NT_SUCCESS(status))
            return status;
        KeStallExecutionProcessor(20);

        /* SPINWAIT(..., 300) microseconds in the Linux original. */
        for (attempt = 0; attempt < 300; attempt++) {
            status = AppleBcmWifiBackplaneRead32(
                Context, WrapperBase + APPLE_BCM_WIFI_AI_RESET_CTL, &value);
            if (!NT_SUCCESS(status))
                return status;
            if ((value & APPLE_BCM_WIFI_AI_RESET) == APPLE_BCM_WIFI_AI_RESET)
                break;
            KeStallExecutionProcessor(1);
        }
        if ((value & APPLE_BCM_WIFI_AI_RESET) == 0) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "core wrapper 0x%08lx did not enter reset (RESET_CTL="
                   "0x%08lx)\n",
                   (ULONG)WrapperBase, value);
            /* DELIBERATE divergence from brcmfmac, which falls through to
             * the in-reset IOCTL configure on SPINWAIT expiry
             * (chip.c:383-390): on this machine-bricking platform a wrapper
             * that will not report reset is refused, not driven blind. */
            return STATUS_IO_TIMEOUT;
        }
    }

    status = AppleBcmWifiBackplaneWrite32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL,
        Reset | APPLE_BCM_WIFI_AI_IOCTL_FGC | APPLE_BCM_WIFI_AI_IOCTL_CLK);
    if (!NT_SUCCESS(status))
        return status;
    (VOID)AppleBcmWifiBackplaneRead32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL, &value);
    return STATUS_SUCCESS;
}

/*
 * AI core reset, ported from brcmf_chip_ai_resetcore() (chip.c:434-490):
 * disable first (so the current core state does not matter), then clear
 * RESET_CTL in a bounded loop (up to 50 tries, 40-60us apart), then
 * IOCTL = postreset | CLK with a readback.
 */
static NTSTATUS
AppleBcmWifiCoreReset(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                      uint32_t WrapperBase, ULONG PreReset, ULONG Reset,
                      ULONG PostReset)
{
    ULONG value = 0;
    ULONG count;
    NTSTATUS status;

    status = AppleBcmWifiCoreDisable(Context, WrapperBase, PreReset, Reset);
    if (!NT_SUCCESS(status))
        return status;

    for (count = 0; count <= 50; count++) {
        status = AppleBcmWifiBackplaneRead32(
            Context, WrapperBase + APPLE_BCM_WIFI_AI_RESET_CTL, &value);
        if (!NT_SUCCESS(status))
            return status;
        if ((value & APPLE_BCM_WIFI_AI_RESET) == 0)
            break;
        (VOID)AppleBcmWifiBackplaneWrite32(
            Context, WrapperBase + APPLE_BCM_WIFI_AI_RESET_CTL, 0);
        KeStallExecutionProcessor(60);
    }
    if ((value & APPLE_BCM_WIFI_AI_RESET) != 0) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "core wrapper 0x%08lx would not leave reset\n",
               (ULONG)WrapperBase);
        /* DELIBERATE divergence from brcmfmac, which issues the final
         * postreset|CLK IOCTL write regardless (chip.c:455-466): a stuck
         * deassert here is refused rather than papered over. */
        return STATUS_IO_TIMEOUT;
    }

    status = AppleBcmWifiBackplaneWrite32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL,
        PostReset | APPLE_BCM_WIFI_AI_IOCTL_CLK);
    if (!NT_SUCCESS(status))
        return status;
    (VOID)AppleBcmWifiBackplaneRead32(
        Context, WrapperBase + APPLE_BCM_WIFI_AI_IOCTL, &value);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBcmWifiHwSetPassiveCores(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    struct apple_bcm_wifi_core_info d11;
    ULONG ioctlValue = 0;
    NTSTATUS status;

    /*
     * brcmf_chip_disable_arm() for CR4/CA7 (chip.c:1083-1092): read the
     * wrapper IOCTL, keep ONLY the CPUHALT bit, then resetcore(prereset=that,
     * reset=CPUHALT, postreset=CPUHALT).
     */
    status = AppleBcmWifiBackplaneRead32(
        Context, hw->ArmCore.wrapper_address + APPLE_BCM_WIFI_AI_IOCTL,
        &ioctlValue);
    if (!NT_SUCCESS(status))
        return status;
    ioctlValue &= APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT;

    status = AppleBcmWifiCoreReset(
        Context, hw->ArmCore.wrapper_address, ioctlValue,
        APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT,
        APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT);
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "could not halt the %s core (0x%08lx)\n",
               hw->ArmIsCa7 ? "ARM CA7" : "ARM CR4", status);
        return status;
    }

    /*
     * Verify the halt actually latched. APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT is
     * the one constant here taken from a header this project cannot grep a
     * definition for, so it is corroborated by observation instead of trusted:
     * if the bit does not read back, the firmware download would race a
     * running CPU and corrupt silently. Refuse instead.
     */
    status = AppleBcmWifiBackplaneRead32(
        Context, hw->ArmCore.wrapper_address + APPLE_BCM_WIFI_AI_IOCTL,
        &ioctlValue);
    if (!NT_SUCCESS(status))
        return status;
    if ((ioctlValue & APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT) == 0) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "CPUHALT (0x%02x) did not latch in the ARM wrapper IOCTL "
               "(reads 0x%08lx). Either the halt bit is not 0x%02x on this "
               "part or the wrapper base 0x%08lx from the EROM is wrong. "
               "Refusing to download firmware into a running CPU\n",
               APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT, ioctlValue,
               APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT,
               (ULONG)hw->ArmCore.wrapper_address);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    HW_LOG(DPFLTR_INFO_LEVEL, "%s core halted (IOCTL=0x%08lx)\n",
           hw->ArmIsCa7 ? "ARM CA7" : "ARM CR4", ioctlValue);

    /*
     * D11 handling. brcmf_chip_ca7_set_passive() (chip.c:1352-1364) resets the
     * single 80211 core with PHYRESET|PHYCLOCKEN / PHYCLOCKEN / PHYCLOCKEN,
     * while cr4_set_passive() only *disables* every D11 core with the comment
     * "Releasing reset ourselves breaks BCM4387 in weird ways"
     * (chip.c:1330-1337).
     *
     * m1n1's 4388 map shows THREE 80211 cores (0x812 rev 87 at 0x18021000,
     * 0x18022000, 0x18023000 -- trace_wlan.py:466-468), i.e. more than either
     * Linux path was written for, and 4388 is 4387's successor. So this
     * follows the conservative branch: disable every D11 core found and let
     * the firmware bring them up. Doing the CA7 reset-and-release on three
     * cores would be extrapolating a single-core sequence with no evidence.
     */
    {
        size_t index;
        ULONG d11Count = 0;

        for (index = 0; index < Context->Erom.core_count; index++) {
            if (Context->Erom.cores[index].core_id !=
                APPLE_BCM_WIFI_CORE_ID_D11)
                continue;
            d11 = Context->Erom.cores[index];
            status = AppleBcmWifiCoreDisable(
                Context, d11.wrapper_address,
                APPLE_BCM_WIFI_D11_IOCTL_PHYRESET |
                    APPLE_BCM_WIFI_D11_IOCTL_PHYCLOCKEN,
                APPLE_BCM_WIFI_D11_IOCTL_PHYCLOCKEN);
            if (!NT_SUCCESS(status)) {
                HW_LOG(DPFLTR_ERROR_LEVEL,
                       "could not disable D11 core at wrapper 0x%08lx "
                       "(0x%08lx)\n",
                       (ULONG)d11.wrapper_address, status);
                return status;
            }
            d11Count++;
        }
        HW_LOG(DPFLTR_INFO_LEVEL,
               "disabled %lu D11 core(s); firmware will release them\n",
               d11Count);
        if (d11Count == 0) {
            HW_LOG(DPFLTR_WARNING_LEVEL, "%s",
                   "no D11 (0x812) core in the EROM -- m1n1's BCM4388 map "
                   "lists three; the radio will not come up\n");
        }
    }
    return STATUS_SUCCESS;
}

/*
 * The bus-core reset from brcmf_pcie_reset_device() (pcie.c:743-808), kept
 * separate from core passivation so the public attach sequence below can
 * preserve Linux's load-bearing order:
 *
 *     set_passive -> watchdog reset -> set_passive -> get_raminfo
 *
 * Earlier versions skipped this reset when RESET_CTL said the ARM was already
 * in reset. That is not equivalent: RESET_CTL describes one core, whereas the
 * watchdog reset re-establishes the PCIe/backplane device state inherited from
 * firmware and pci.sys.
 *
 * CORRECTED 2026-08-08 (0.68.0.0). This function used to port only the
 * ChipCommon rev < 65 branch -- the bare watchdog=4 write -- on a die whose
 * ChipCommon is rev 75. brcmf_pcie_reset_device() (pcie.c:767-788) on a
 * rev >= 65 part instead programs a SCOPED subsystem reset: the watchdog
 * register's top nibble (CC_WD_ENABLE_MASK) selects WHAT the expiring
 * counter resets, so a bare 4 clears the enable nibble and arms a counter
 * that resets NOTHING. That is exactly consistent with what this driver had
 * measured and mis-read as reassurance: "watchdog=4 preserves both PCI BAR
 * programming and a live BAR2 TCM decode" is what a reset that never
 * happened looks like, and it left every subsequent stage running on state
 * inherited from iBoot/pci.sys -- the leading explanation (audits W1/W2) for
 * the signed firmware coming up on only ~2 of 7 boots. The scope mask here
 * is F0-only (PCIe2 rev 74 >= 66 drops ALL_FN, pcie.c:770-772), which also
 * leaves the Bluetooth function 1 untouched by construction.
 *
 * TWO SLOTS (0.69.0.0). The reference runs this exact reset at BOTH ends of
 * a device's life: on attach via brcmf_pcie_buscore_reset()
 * (pcie.c:2228-2249) and on the way OUT -- brcmf_pcie_remove()
 * (pcie.c:2977) and the .reset bus op brcmf_pcie_reset() (pcie.c:1721) both
 * end with brcmf_pcie_reset_device() so the device is left quiesced rather
 * than abandoned mid-master. The Slot argument only selects WHICH telemetry
 * words receive the receipt (release_watchdog_* for the release slot, so the
 * release run can never overwrite the attach-time record a post-mortem reads
 * first); the bus sequence is byte-identical in both slots, and stays
 * F0-scoped in both.
 */
enum apple_bcm_wifi_watchdog_slot {
    APPLE_BCM_WIFI_WATCHDOG_SLOT_ATTACH = 0,
    APPLE_BCM_WIFI_WATCHDOG_SLOT_RELEASE = 1,
};

static NTSTATUS
AppleBcmWifiHwWatchdogReset(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            enum apple_bcm_wifi_watchdog_slot Slot)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG linkStatusControl = 0;
    ULONG vendorDevice = 0xffffffffu;
    ULONG mailboxInt = 0;
    uint32_t *stateWord;
    uint32_t *maskWord;
    uint32_t *intPreWord;
    uint32_t *intPostWord;
    uint32_t *mailboxWord;
    NTSTATUS status;
    NTSTATUS restoreStatus;

    if (Slot == APPLE_BCM_WIFI_WATCHDOG_SLOT_RELEASE) {
        stateWord = &Context->StartTelemetry.release_watchdog_state;
        maskWord = &Context->StartTelemetry.release_watchdog_ssreset_mask;
        intPreWord = &Context->StartTelemetry.release_watchdog_intstatus_pre;
        intPostWord = &Context->StartTelemetry.release_watchdog_intstatus_post;
        mailboxWord = &Context->StartTelemetry.release_watchdog_mailboxint;
    } else {
        stateWord = &Context->StartTelemetry.watchdog_reset_state;
        maskWord = &Context->StartTelemetry.watchdog_ssreset_mask;
        intPreWord = &Context->StartTelemetry.watchdog_intstatus_pre;
        intPostWord = &Context->StartTelemetry.watchdog_intstatus_post;
        mailboxWord = &Context->StartTelemetry.watchdog_mailboxint;
    }

    status = AppleBcmWifiConfigRead32(
        Context, APPLE_BCM_WIFI_CFGREG_LINK_STATUS_CTRL, &linkStatusControl);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleBcmWifiConfigWrite32(
        Context, APPLE_BCM_WIFI_CFGREG_LINK_STATUS_CTRL,
        linkStatusControl & ~APPLE_BCM_WIFI_LINK_CTRL_ASPM_MASK);
    if (!NT_SUCCESS(status))
        return status;

    *stateWord = APPLE_BCM_WIFI_WATCHDOG_ATTEMPTED;
    if (hw->ChipCommon.revision >= APPLE_BCM_WIFI_CC_SSRESET_MIN_REV) {
        /* The rev>=65 scoped SSRESET, a line-for-line port of
         * pcie.c:767-788. */
        ULONG mask = APPLE_BCM_WIFI_CC_WD_SSRESET_PCIE_F0_EN;
        ULONG watchdogValue = 0;
        ULONG intStatus = 0;

        if (hw->Pcie2.revision < APPLE_BCM_WIFI_PCIE2_SSRESET_F0_ONLY_REV)
            mask |= APPLE_BCM_WIFI_CC_WD_SSRESET_PCIE_ALL_FN_EN;

        *stateWord |= APPLE_BCM_WIFI_WATCHDOG_SSRESET_BRANCH;
        if ((mask & APPLE_BCM_WIFI_CC_WD_SSRESET_PCIE_ALL_FN_EN) != 0)
            *stateWord |= APPLE_BCM_WIFI_WATCHDOG_SSRESET_ALL_FN;
        *maskWord = mask;

        status = AppleBcmWifiBackplaneRead32(
            Context, hw->ChipCommon.base_address + APPLE_BCM_WIFI_CC_WATCHDOG,
            &watchdogValue);
        if (NT_SUCCESS(status)) {
            /* Program the reset SCOPE first, then arm counter = 4. */
            watchdogValue =
                (watchdogValue & ~APPLE_BCM_WIFI_CC_WD_ENABLE_MASK) | mask;
            status = AppleBcmWifiBackplaneWrite32(
                Context,
                hw->ChipCommon.base_address + APPLE_BCM_WIFI_CC_WATCHDOG,
                watchdogValue);
        }
        if (NT_SUCCESS(status)) {
            watchdogValue =
                (watchdogValue & ~APPLE_BCM_WIFI_CC_WD_COUNTER_MASK) | 4u;
            status = AppleBcmWifiBackplaneWrite32(
                Context,
                hw->ChipCommon.base_address + APPLE_BCM_WIFI_CC_WATCHDOG,
                watchdogValue);
        }
        if (NT_SUCCESS(status)) {
            AppleBcmWifiStallMs(10);
            /* W1C the SSRESET-done bit in intstatus (pcie.c:784-787). */
            status = AppleBcmWifiBackplaneRead32(
                Context,
                hw->ChipCommon.base_address + APPLE_BCM_WIFI_CC_INTSTATUS,
                &intStatus);
            if (NT_SUCCESS(status)) {
                *intPreWord = intStatus;
                *stateWord |= APPLE_BCM_WIFI_WATCHDOG_INTSTATUS_PRE_READ;
                status = AppleBcmWifiBackplaneWrite32(
                    Context,
                    hw->ChipCommon.base_address + APPLE_BCM_WIFI_CC_INTSTATUS,
                    intStatus | mask);
            }
            if (NT_SUCCESS(status)) {
                *stateWord |= APPLE_BCM_WIFI_WATCHDOG_SSRESET_ACKED;
                /* One extra read-only sample so the record can say whether
                 * the W1C took. Additive over the reference. */
                if (NT_SUCCESS(AppleBcmWifiBackplaneRead32(
                        Context,
                        hw->ChipCommon.base_address +
                            APPLE_BCM_WIFI_CC_INTSTATUS,
                        &intStatus))) {
                    *intPostWord = intStatus;
                    *stateWord |= APPLE_BCM_WIFI_WATCHDOG_INTSTATUS_POST_READ;
                }
            }
        }
    } else {
        /* The legacy rev<65 branch this function used to be. */
        *stateWord |= APPLE_BCM_WIFI_WATCHDOG_LEGACY_BRANCH;
        status = AppleBcmWifiBackplaneWrite32(
            Context, hw->ChipCommon.base_address + APPLE_BCM_WIFI_CC_WATCHDOG,
            4u);
        if (NT_SUCCESS(status))
            AppleBcmWifiStallMs(100);
    }

    /* Keep ASPM disabled after SSRESET: on S4 resume pci.sys restores saved
     * Link Control bits (including ASPM) across D3cold -> D0, and re-enabling
     * ASPM on BCM4388 triggers dual-function PCIe2 Error Attention / TRAP 4
     * at first idle dvfs:1->0. */
    restoreStatus = AppleBcmWifiConfigWrite32(
        Context, APPLE_BCM_WIFI_CFGREG_LINK_STATUS_CTRL,
        linkStatusControl & ~APPLE_BCM_WIFI_LINK_CTRL_ASPM_MASK);
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "ChipCommon watchdog reset write failed (0x%08lx)\n", status);
        return status;
    }
    if (!NT_SUCCESS(restoreStatus))
        return restoreStatus;

    /* Do not carry any pre-reset fast-path proof across a chip reset. */
    hw->Pcie2WindowLatched = FALSE;
    hw->FixedPcie2Verified = FALSE;
    hw->TcmDecodeProven = FALSE;

    status = AppleBcmWifiConfigRead32(
        Context, APPLE_BCM_WIFI_PCI_CFG_VENDOR_DEVICE, &vendorDevice);
    if (!NT_SUCCESS(status) ||
        (vendorDevice != ((APPLE_BCM4388_WIFI_DEVICE_ID << 16) |
                          APPLE_BCM_WIFI_VENDOR_ID) &&
         vendorDevice != ((APPLE_BCM4378_WIFI_DEVICE_ID << 16) |
                          APPLE_BCM_WIFI_VENDOR_ID) &&
         vendorDevice != ((APPLE_BCM4387_WIFI_DEVICE_ID << 16) |
                          APPLE_BCM_WIFI_VENDOR_ID))) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "Wi-Fi function did not survive the attach watchdog reset "
               "(status 0x%08lx, vendor/device 0x%08lx)\n",
               status, vendorDevice);
        return NT_SUCCESS(status) ? STATUS_DEVICE_NOT_CONNECTED : status;
    }

    /*
     * Ack whatever MAILBOXINT latched across the reset, exactly where
     * brcmf_pcie_buscore_reset() does it -- immediately after
     * reset_device(), before the second set_passive and long before the MSI
     * is connected (pcie.c:2238-2246: read the rev-selected MAILBOXINT,
     * write the value back unless it reads 0xffffffff). Without this the
     * first mask/ack happens only at download entry, after interrupt
     * connect, so a status bit latched across the attach reset sits pending
     * at connect time. Neither the latched window nor the fixed aperture is
     * armed this early, so the register is reached through the windowed
     * path, like every other register in this function.
     */
    status = AppleBcmWifiBackplaneRead32(
        Context, hw->Pcie2.base_address + hw->Reg.MailboxInt, &mailboxInt);
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "post-reset MAILBOXINT read failed (0x%08lx)\n", status);
        return status;
    }
    *mailboxWord = mailboxInt;
    *stateWord |= APPLE_BCM_WIFI_WATCHDOG_MAILBOXINT_READ;
    if (mailboxInt != 0xffffffffu) {
        status = AppleBcmWifiBackplaneWrite32(
            Context, hw->Pcie2.base_address + hw->Reg.MailboxInt, mailboxInt);
        if (!NT_SUCCESS(status))
            return status;
        *stateWord |= APPLE_BCM_WIFI_WATCHDOG_MAILBOXINT_ACKED;
    }

    if (Slot == APPLE_BCM_WIFI_WATCHDOG_SLOT_ATTACH) {
        /* The warm-restart question, answered as a number: >= 2 after one
         * ReleaseHardware -> PrepareHardware cycle means the re-attach
         * genuinely re-ran the SSRESET rather than inheriting the first
         * one's result. Counted only on completion, so a reset that failed
         * partway never inflates it. */
        Context->StartTelemetry.attach_ssreset_count++;
    }

    HW_LOG(DPFLTR_INFO_LEVEL,
           "completed upstream PCIe %s watchdog reset (%s, state 0x%03lx, "
           "mailboxint 0x%08lx) with ASPM restored\n",
           Slot == APPLE_BCM_WIFI_WATCHDOG_SLOT_RELEASE ? "release-quiesce"
                                                        : "attach",
           (*stateWord & APPLE_BCM_WIFI_WATCHDOG_SSRESET_BRANCH) != 0
               ? "rev>=65 scoped SSRESET"
               : "legacy watchdog=4",
           (ULONG)*stateWord, mailboxInt);
    return STATUS_SUCCESS;
}

/*
 * Re-arm the sys_mem decoder after the real D0 transition.
 *
 * MEASURED on cold J414s hardware, 2026-08-05:
 *
 *   initial wrapper                  IOCTL=0 RESET_CTL=1
 *   direct BAR2 RAM window           external abort
 *   IOCTL <- FGC|CLK                 3
 *   RESET_CTL <- 0                   existing reset deasserted in one write
 *   IOCTL <- CLK                     1
 *   direct BAR2 [RamBase, RAM top]   readable and writable
 *
 * Repeating brcmf_pcie_attach()'s REG_BAR2_CONFIG read/write-back afterwards
 * leaves both ends of the RAM window readable, so that transaction is not the
 * operation losing the decode.
 *
 * Candidate 0.38 used AppleBcmWifiCoreReset() here. That is stronger than the
 * measured transition: when RESET_CTL was already clear it ASSERTED a new
 * sys_mem reset, and the live wrapper was then observed to remain stuck at 1
 * after 51 deassert attempts. That destroys the decoder and explains the
 * first BAR2+RamBase read abort in 0.38. This function therefore has a hard
 * safety rule: it may clear a reset inherited from the watchdog, but it must
 * never assert RESET_CTL itself. For an already-up core it only pulses FGC.
 *
 * This runs only on the first native D0 attach, before firmware is copied or
 * CA7 is released. Do not probe BAR2 here: a failed proof read is itself a
 * synchronous external abort on this platform. The first ordinary firmware
 * readback remains the end-to-end proof.
 */
static NTSTATUS
AppleBcmWifiHwRearmSysMemDecoderForD0(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG ioctlPre = 0;
    ULONG resetCtlPre = 0;
    ULONG ioctlPost = 0;
    ULONG resetCtlPost = 0;
    ULONG value = 0;
    ULONG attempt;
    NTSTATUS status;

    Context->StartTelemetry.d0_sys_mem_reinit_entered = 1u;
    hw->TcmWindowProven = FALSE;
    hw->TcmDecodeProven = FALSE;

    if (!hw->SysMemPresent) {
        if (!hw->ArmIsCa7) {
            status = AppleBcmWifiReadCoreState(
                Context, hw->ArmCore.wrapper_address, &ioctlPre, &resetCtlPre);
            Context->StartTelemetry.d0_sys_mem_ioctl_before = (uint32_t)ioctlPre;
            Context->StartTelemetry.d0_sys_mem_reset_ctl_before =
                (uint32_t)resetCtlPre;
            if (!NT_SUCCESS(status))
                goto done;
            if ((resetCtlPre & APPLE_BCM_WIFI_AI_RESET) != 0u ||
                (ioctlPre & (APPLE_BCM_WIFI_AI_IOCTL_FGC |
                             APPLE_BCM_WIFI_AI_IOCTL_CLK)) !=
                    APPLE_BCM_WIFI_AI_IOCTL_CLK) {
                status = AppleBcmWifiCoreReset(
                    Context, hw->ArmCore.wrapper_address,
                    ioctlPre & APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT,
                    APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT,
                    APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT);
                if (!NT_SUCCESS(status))
                    goto done;
            }
            (VOID)AppleBcmWifiReadCoreState(Context, hw->ArmCore.wrapper_address,
                                            &ioctlPost, &resetCtlPost);
            Context->StartTelemetry.d0_sys_mem_ioctl_after = (uint32_t)ioctlPost;
            Context->StartTelemetry.d0_sys_mem_reset_ctl_after =
                (uint32_t)resetCtlPost;
            Context->StartTelemetry.d0_sys_mem_edge_performed = 1u;
            status = STATUS_SUCCESS;
            goto done;
        }
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto done;
    }

    status = AppleBcmWifiReadCoreState(
        Context, hw->SysMem.wrapper_address, &ioctlPre, &resetCtlPre);
    Context->StartTelemetry.d0_sys_mem_ioctl_before = (uint32_t)ioctlPre;
    Context->StartTelemetry.d0_sys_mem_reset_ctl_before =
        (uint32_t)resetCtlPre;
    if (!NT_SUCCESS(status))
        goto done;

    /*
     * ==================================================================
     * THE EDGE. UNCONDITIONAL, AND THAT IS THE WHOLE POINT. (0.41.0.0)
     * ==================================================================
     *
     * MEASURED 2026-08-06 in m1n1, on this part, before any driver ran:
     *
     *   window -> 0x18124000, before:  IOCTL 0x0  RESET_CTL 0x1
     *   IOCTL<-0x3, RESET<-0x1  assert    -> [0x3, 0x1]
     *   IOCTL<-0x3, RESET<-0x0  deassert  -> [0x3, 0x0]
     *   IOCTL<-0x1              clk only  -> [0x1, 0x0]
     *   BAR2+0x200000 -> 0xdd404082, +0x280000 -> 0x08864190,
     *   BAR2+0x3ffffc -> 0xe0362ac2      (varied, non-repeating SRAM)
     *
     * The aperture opened. It opened with HAVEHT still CLEAR and with three
     * of five power domains still unpowered, so neither the HT clock nor the
     * power domains are preconditions -- both of those levers are real and
     * neither is on this path.
     *
     * WHY THE ASSERT MUST BE UNCONDITIONAL. In m1n1 the core is found HELD
     * IN RESET (RESET_CTL 0x1) and the reset->up transition is what arms the
     * decoder. Windows inherits the core ALREADY OUT of reset -- the live
     * 0.38 record reads d0_sys_mem_reset_ctl_before = 0 -- so 0.39's
     * "deassert only a reset that was already present" guard skipped the
     * RESET_CTL write entirely and performed NO TRANSITION AT ALL. It then
     * reported success, because writing IOCTL twice is exactly what it was
     * told to do. That is why a re-arm that "succeeded" on every boot never
     * opened the aperture.
     *
     * So the assert happens even though RESET_CTL reads 0. Every step is
     * verified through BAR0 -- which is safe in every state this part has
     * ever been observed in -- so the 0.38 "core left permanently in reset"
     * failure is DETECTED here and refused, instead of being discovered by
     * the first BAR2 access taking the machine down.
     */
    status = AppleBcmWifiBackplaneWrite32(
        Context, hw->SysMem.wrapper_address + APPLE_BCM_WIFI_AI_IOCTL,
        APPLE_BCM_WIFI_AI_IOCTL_FGC | APPLE_BCM_WIFI_AI_IOCTL_CLK);
    if (!NT_SUCCESS(status))
        goto done;
    status = AppleBcmWifiBackplaneWrite32(
        Context, hw->SysMem.wrapper_address + APPLE_BCM_WIFI_AI_RESET_CTL,
        APPLE_BCM_WIFI_AI_RESET);
    if (!NT_SUCCESS(status))
        goto done;
    status = AppleBcmWifiBackplaneRead32(
        Context, hw->SysMem.wrapper_address + APPLE_BCM_WIFI_AI_RESET_CTL,
        &value);
    if (!NT_SUCCESS(status))
        goto done;
    Context->StartTelemetry.d0_sys_mem_reset_asserted = (uint32_t)value;
    if ((value & APPLE_BCM_WIFI_AI_RESET) == 0u) {
        /* A dropped assert would fake a successful edge. Refuse instead. */
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "sys_mem RESET_CTL did not latch the assert (read 0x%08lx); "
               "refusing to claim an edge that did not happen\n",
               value);
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }
    KeStallExecutionProcessor(60);

    status = AppleBcmWifiBackplaneWrite32(
        Context, hw->SysMem.wrapper_address + APPLE_BCM_WIFI_AI_IOCTL,
        APPLE_BCM_WIFI_AI_IOCTL_FGC | APPLE_BCM_WIFI_AI_IOCTL_CLK);
    if (!NT_SUCCESS(status))
        goto done;
    for (attempt = 0; attempt <= 50; attempt++) {
        status = AppleBcmWifiBackplaneWrite32(
            Context,
            hw->SysMem.wrapper_address + APPLE_BCM_WIFI_AI_RESET_CTL, 0u);
        if (!NT_SUCCESS(status))
            goto done;
        status = AppleBcmWifiBackplaneRead32(
            Context,
            hw->SysMem.wrapper_address + APPLE_BCM_WIFI_AI_RESET_CTL,
            &value);
        if (!NT_SUCCESS(status))
            goto done;
        if ((value & APPLE_BCM_WIFI_AI_RESET) == 0u)
            break;
        KeStallExecutionProcessor(60);
    }
    if ((value & APPLE_BCM_WIFI_AI_RESET) != 0u) {
        /* THE 0.38 FAILURE, caught before it can matter. */
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "sys_mem is stuck in reset after the deassert. The core is "
               "held; BAR2 will not decode and nothing may touch it\n");
        status = STATUS_IO_TIMEOUT;
        goto done;
    }
    Context->StartTelemetry.d0_sys_mem_edge_performed = 1u;

    status = AppleBcmWifiBackplaneWrite32(
        Context, hw->SysMem.wrapper_address + APPLE_BCM_WIFI_AI_IOCTL,
        APPLE_BCM_WIFI_AI_IOCTL_CLK);
    if (!NT_SUCCESS(status))
        goto done;
    status = AppleBcmWifiBackplaneRead32(
        Context, hw->SysMem.wrapper_address + APPLE_BCM_WIFI_AI_IOCTL,
        &value);
    if (!NT_SUCCESS(status))
        goto done;

    status = AppleBcmWifiReadCoreState(
        Context, hw->SysMem.wrapper_address, &ioctlPost, &resetCtlPost);
    Context->StartTelemetry.d0_sys_mem_ioctl_after = (uint32_t)ioctlPost;
    Context->StartTelemetry.d0_sys_mem_reset_ctl_after =
        (uint32_t)resetCtlPost;
    if (!NT_SUCCESS(status))
        goto done;

    if ((ioctlPost & (APPLE_BCM_WIFI_AI_IOCTL_FGC |
                      APPLE_BCM_WIFI_AI_IOCTL_CLK)) !=
            APPLE_BCM_WIFI_AI_IOCTL_CLK ||
        (resetCtlPost & APPLE_BCM_WIFI_AI_RESET) != 0u) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "sys_mem decoder re-arm completed with an invalid wrapper "
               "state (IOCTL=0x%08lx RESET_CTL=0x%08lx)\n",
               ioctlPost, resetCtlPost);
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }

    HW_LOG(DPFLTR_INFO_LEVEL,
           "re-armed the direct-TCM sys_mem decoder in D0 without asserting "
           "a new reset "
           "(IOCTL 0x%08lx/RESET 0x%08lx -> IOCTL 0x%08lx/RESET "
           "0x%08lx)\n",
           ioctlPre, resetCtlPre, ioctlPost, resetCtlPost);
    status = STATUS_SUCCESS;

done:
    Context->StartTelemetry.d0_sys_mem_reinit_status = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "could not re-arm the sys_mem decoder in D0 "
               "(0x%08lx)\n",
               status);
    }
    return status;
}

/*
 * ==========================================================================
 * THE BISECTION PROBE (0.43.0.0). THIS READ IS THE ONE THAT KILLS MACHINES.
 * ==========================================================================
 *
 * MEASURED on bare metal 2026-08-06: the device is exonerated on every axis
 * reachable from the m1n1 proxy. The edge opens BAR2 from BOTH possible
 * starting states; once open the aperture survives every config-space write,
 * every BAR0-window value, MSI programming and enable, the REG_BAR2_CONFIG
 * (0x4E0) write-back, TLCNTRL_5, mailbox mask/ack, and 8/16/32-bit reads and
 * writes; and its bounds match this driver's derived window to the word
 * (live to +0x2dfffc, aborts at +0x2e0000). Under Windows the same driver
 * performs the same verified edge and the first BAR2 access still aborts.
 *
 * So the only surviving claim is "the aperture is closed somewhere between
 * the edge and the copy" -- and nothing in the record could say WHERE.
 *
 * This makes it say where. The read below is the exact instruction that has
 * taken this machine down eleven times, and that is deliberate: it is issued
 * on a path that was going to die at the copy regardless, so the only thing
 * it changes is whether the death is located.
 *
 * The ordering is the whole design:
 *   1. stamp tcm_probe_attempted with this slot
 *   2. FLUSH -- the record must be on disk before the dangerous instruction
 *   3. issue the read
 *   4. stamp the value and tcm_probe_succeeded
 * A record with a slot bit in `attempted` and not in `succeeded` says the
 * guest died inside that exact probe. That is the measurement.
 *
 * Deliberately does NOT go through TcmRead32(): the planner gate is not armed
 * this early, and routing around it here is honest because this function's
 * entire purpose is to touch the aperture before anything has proven it. It
 * does its own bounds check against the granted length so it can never leave
 * the mapping.
 *
 * OPT-IN as of 0.46.0.0 (TcmProbeArmed, default 0): the AFTER_D0_EDGE slot
 * runs inside EvtDeviceD0Entry, before the TCM gate, so on a cold start it
 * ends the boot at stage 9 before anything else can be measured. It located
 * the closure, which is what it was for; it does not get to stay armed.
 */
static VOID
AppleBcmWifiHwProbeTcmRamBase(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                              uint32_t Slot)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG value;

    /* Per-slot, not all-or-nothing: slot 0x1 is measured to fault on both
     * warm and cold starts, so arming the useful slots must not require
     * arming the one that ends the boot. */
    if ((AppleBcmWifiHwReadParameterUlong(APPLE_BCM_WIFI_REG_TCM_PROBE_ARMED,
                                          0u) & Slot) == 0u)
        return;
    if (Context->Bar2 == NULL || Context->Bar2Length < sizeof(ULONG) ||
        hw->RamBase > Context->Bar2Length - sizeof(ULONG))
        return;
    if ((hw->RamBase & 3u) != 0u)
        return;

    Context->StartTelemetry.tcm_probe_attempted |= Slot;
    AppleBcmWifiHwPublishTelemetryAtSite(
        Context, APPLE_BCM_WIFI_PUBLISH_SITE_TCM_RAMBASE_PROBE, TRUE);

    HW_LOG(DPFLTR_WARNING_LEVEL,
           "probing BAR2 + 0x%08lx (slot 0x%lx). If the guest stops here, the "
           "record already on disk says so\n",
           hw->RamBase, (ULONG)Slot);

    value = HwRead32(Context, Context->Bar2, hw->RamBase);

    switch (Slot) {
    case APPLE_BCM_WIFI_TCM_PROBE_AFTER_D0_EDGE:
        Context->StartTelemetry.tcm_probe_value_d0 = (uint32_t)value;
        break;
    case APPLE_BCM_WIFI_TCM_PROBE_DOWNLOAD_ENTRY:
        Context->StartTelemetry.tcm_probe_value_download = (uint32_t)value;
        break;
    case APPLE_BCM_WIFI_TCM_PROBE_AFTER_REEDGE:
        Context->StartTelemetry.tcm_probe_value_reedge = (uint32_t)value;
        break;
    default:
        break;
    }
    Context->StartTelemetry.tcm_probe_succeeded |= Slot;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "BAR2 + 0x%08lx answered 0x%08lx at slot 0x%lx: the aperture is "
           "LIVE at this point in bring-up\n",
           hw->RamBase, value, (ULONG)Slot);
}

/*
 * ==========================================================================
 * THE CA7 WRAPPER, ACTUALLY READ. (0.45.0.0)
 * ==========================================================================
 *
 * This replaces the "not attempted" sentinel that has stood in for the ARM
 * core's state since 0.20.0.0. That version read this wrapper through the
 * dynamic BAR0 window in the PRE-EDGE dead state and bugchecked the machine
 * (ESR 0x92000010, FAR 0x5c20f0408 == BAR0 + 0x408). The read was removed and
 * both fields were hardcoded to 0xffffffff -- which every subsequent reader,
 * including this one, could reasonably mistake for a measured dead aperture.
 *
 * MEASURED 2026-08-06 in m1n1: the CA7 wrapper at 0x18120000 answers FROM
 * COLD -- IOCTL 0x00000000, RESET_CTL 0x00000001, present and held in reset.
 * The 0.20.0.0 bugcheck was the dead-BAR0 state, not a property of this
 * register.
 *
 * It is also INDEPENDENT of sys_mem. The sys_mem edge that opens BAR2 leaves
 * CA7 at RESET_CTL 1. "The edge fixes it" has been true for everything else
 * this week and is NOT true here; the two cores need separate handling, and
 * that is worth stating because the opposite assumption is now a habit.
 *
 * WINDOW DISCIPLINE. These reads only mean anything if the dynamic window
 * actually moved onto the ARM wrapper. If the config-0x80 write were dropped,
 * the window would still be wherever it was and the "ARM core" values would
 * be some other core's registers -- plausible, wrong, and unfalsifiable after
 * the fact. So each capture cross-checks the windowed page against the FIXED
 * PCIe2 alias at BAR0+0x2000, which never moves: if they read the same word,
 * the window did not move and the receipt says so instead of the values
 * lying.
 */
static VOID
AppleBcmWifiHwCaptureArmCoreState(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  ULONG Slot)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG ioctl = 0;
    ULONG resetCtl = 0;

    Context->StartTelemetry.arm_wrapper_address =
        (uint32_t)hw->ArmCore.wrapper_address;

    /*
     * Gated on the edge for the same reason every other BAR0-window access
     * is: "cold" on this part means "before the sys_mem edge", and that is
     * the state 0.20.0.0 died in. m1n1 says this wrapper is readable cold,
     * but m1n1 is not carrying a live Windows guest.
     */
    if (Context->StartTelemetry.d0_sys_mem_edge_performed == 0u &&
        Context->StartTelemetry.tcm_reedge_performed == 0u) {
        Context->StartTelemetry.arm_state_valid |=
            APPLE_BCM_WIFI_ARM_STATE_SKIPPED_NO_EDGE;
        return;
    }
    if (hw->ArmCore.wrapper_address == 0)
        return;

    if (!NT_SUCCESS(AppleBcmWifiBackplaneRead32(
            Context, hw->ArmCore.wrapper_address + APPLE_BCM_WIFI_AI_IOCTL,
            &ioctl)))
        return;
    if (!NT_SUCCESS(AppleBcmWifiBackplaneRead32(
            Context, hw->ArmCore.wrapper_address + APPLE_BCM_WIFI_AI_RESET_CTL,
            &resetCtl)))
        return;

    /*
     * ==================================================================
     * DID THE WINDOW MOVE? THIS CHECK TOOK THE MACHINE DOWN. (0.63.0.0)
     * ==================================================================
     *
     * It used to be:
     *
     *     windowed = HwRead32(Context->Bar0, 0u);
     *
     * a RAW, UNGUARDED MMIO read at offset 0 of whatever page config-0x80
     * currently selects -- no NULL check, no length check, unlike the aliased
     * read beside it. By this point the two BackplaneRead32 calls above have
     * pointed that window at the ARM core's AI wrapper, and offset 0 of an AI
     * wrapper page is not an implemented register. It decoded by luck.
     *
     * MEASURED 2026-08-06: ESR 0x92000010 EC 0x24 DABORT_LOWER, an EXTERNAL
     * ABORT, with FAR = BAR0 + 0, x1 = 0 and x8 == x0 -- HwRead32(Bar0, 0)
     * exactly. That is the cold-BAR0 family the audit recorded at +0x11084
     * and believed retired. It did not regress; it was never safe, and an
     * unrelated recompile moved it far enough to stop being lucky. Same
     * instruction-drift signature the audit documented as
     * 0x11c78 -> 0x11c98 -> 0x11e2c -> 0x11e30: one read moving across
     * builds, not several sites.
     *
     * It cost the guest, which is a six-minute WinPE recovery instead of a
     * ninety-second cycle -- the difference between a diagnostic and a tax.
     *
     * AND THE CHECK WAS REDUNDANT ALL ALONG. AppleBcmWifiWindowedPrepare()
     * already proves the window moved, and proves it BETTER: it writes
     * config-0x80 and READS THE REGISTER BACK, refusing with
     * STATUS_DEVICE_PROTOCOL_ERROR unless the readback equals the page base
     * it asked for. Both BackplaneRead32 calls above went through it and both
     * returned success, so reaching this line already means the window is on
     * the wrapper's page by a config-space receipt.
     *
     * That is strictly stronger than comparing two MMIO words, which could
     * always coincide by accident and report "the window did not move" when
     * it had. So the receipt now comes from the proof that already exists,
     * and the read that could abort is gone rather than gated: a guard would
     * have left the hazard in place for the next caller to trip over.
     */

    if (Slot == APPLE_BCM_WIFI_ARM_SLOT_AT_TIMEOUT) {
        /*
         * THE THIRD SAMPLE (0.62.0.0). Taken when the firmware-up wait gives
         * up, which is the only point that can distinguish a core still
         * executing and stuck from one a fault or watchdog has pulled back
         * into reset. The first two samples both happen before the CA7 has
         * done anything at all.
         */
        Context->StartTelemetry.arm_ioctl_at_timeout = (uint32_t)ioctl;
        Context->StartTelemetry.arm_reset_ctl_at_timeout = (uint32_t)resetCtl;
        Context->StartTelemetry.arm_state_valid |=
            APPLE_BCM_WIFI_ARM_STATE_TIMEOUT_READ;
        /* Unconditional: WindowedPrepare() read config-0x80 back and
         * refused unless it matched, so getting here IS the proof. */
        Context->StartTelemetry.arm_state_valid |=
            APPLE_BCM_WIFI_ARM_STATE_TIMEOUT_WINDOWED;
    } else if (Slot == APPLE_BCM_WIFI_ARM_SLOT_AFTER_RELEASE) {
        Context->StartTelemetry.arm_ioctl_after = (uint32_t)ioctl;
        Context->StartTelemetry.arm_reset_ctl_after = (uint32_t)resetCtl;
        Context->StartTelemetry.arm_state_valid |=
            APPLE_BCM_WIFI_ARM_STATE_AFTER_READ;
        /* Unconditional: WindowedPrepare() read config-0x80 back and
         * refused unless it matched, so getting here IS the proof. */
        Context->StartTelemetry.arm_state_valid |=
            APPLE_BCM_WIFI_ARM_STATE_AFTER_WINDOWED;
        /* Retire the sentinel: these two now carry a real measurement. */
        Context->StartTelemetry.firmware_arm_ioctl_post = (uint32_t)ioctl;
        Context->StartTelemetry.firmware_arm_reset_ctl_post =
            (uint32_t)resetCtl;
    } else {
        Context->StartTelemetry.arm_ioctl_before = (uint32_t)ioctl;
        Context->StartTelemetry.arm_reset_ctl_before = (uint32_t)resetCtl;
        Context->StartTelemetry.arm_state_valid |=
            APPLE_BCM_WIFI_ARM_STATE_BEFORE_READ;
        /* Unconditional: WindowedPrepare() read config-0x80 back and
         * refused unless it matched, so getting here IS the proof. */
        Context->StartTelemetry.arm_state_valid |=
            APPLE_BCM_WIFI_ARM_STATE_BEFORE_WINDOWED;
    }

    HW_LOG(DPFLTR_INFO_LEVEL,
           "CA7 wrapper 0x%08lx %s release: IOCTL 0x%08lx RESET_CTL 0x%08lx "
           "(CPUHALT %s, core %s)\n",
           (ULONG)hw->ArmCore.wrapper_address,
           Slot == APPLE_BCM_WIFI_ARM_SLOT_AT_TIMEOUT
               ? "at wait timeout,"
               : (Slot == APPLE_BCM_WIFI_ARM_SLOT_AFTER_RELEASE ? "after"
                                                                : "before"),
           ioctl, resetCtl,
           (ioctl & APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT) ? "SET" : "clear",
           (resetCtl & APPLE_BCM_WIFI_AI_RESET) ? "IN RESET" : "running");
}

/*
 * Stamp and FLUSH how far the download got. Called only after a step has
 * COMPLETED, so the record names the last thing that finished and the failure
 * is in whatever comes next.
 *
 * MEASURED 2026-08-06, 0.48 gen 57: the backplane route carried the entire
 * image and the record still could not say what happened afterwards, because
 * the last publish in AppleBcmWifiHwDownloadFirmware() sits 316 lines before
 * its end. Everything from the read-back to the CA7 release ran, or did not,
 * invisibly. This is the same blind window tcm_first_write_performed had, one
 * stage further down, and it gets the same fix rather than another inference.
 */
static VOID
AppleBcmWifiHwMarkDownloadStep(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               uint32_t Step)
{
    Context->StartTelemetry.download_step = Step;
    AppleBcmWifiHwPublishTelemetryAtSite(
        Context, APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP, TRUE);
    HW_LOG(DPFLTR_INFO_LEVEL, "download step %lu completed\n", (ULONG)Step);
}

/*
 * Sample four SRAM words either side of the CA7 release, and record which
 * changed. See the block comment on post_release_offsets in
 * AppleBcmWifiTelemetry.h: with the image verified in SRAM and the core
 * released and unhalted, "running but writing somewhere we are not watching"
 * and "never started" need completely different fixes, and nothing in the
 * record could tell them apart.
 *
 * Goes through TcmRead32(), so it follows the selected backend -- on the
 * backplane route it issues no BAR2 transaction and cannot abort. A refused
 * read leaves the slot alone rather than recording a zero that would read
 * like a measurement.
 */
static VOID
AppleBcmWifiHwSamplePostRelease(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                BOOLEAN After)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG offsets[APPLE_BCM_WIFI_POST_RELEASE_SAMPLES];
    ULONG index;

    offsets[0] = hw->RamBase;
    offsets[1] = (hw->RamSize >= 4u) ? (hw->RamBase + hw->RamSize - 4u) : 0u;
    offsets[2] = (ULONG)Context->StartTelemetry.firmware_vstatus_address;
    offsets[3] = (ULONG)Context->StartTelemetry.firmware_trailer_address;

    for (index = 0; index < APPLE_BCM_WIFI_POST_RELEASE_SAMPLES; index++) {
        ULONG value = 0;

        if (index == 2u && offsets[index] == 0u && !hw->ArmIsCa7 &&
            (Context->ChipCommonId & 0xffffu) == APPLE_BCM_WIFI_CHIP_ID_4378 &&
            Context->Bar2 != NULL && Context->Bar2Length >= 4u) {
            value = HwRead32(Context, Context->Bar2, 0u);
        } else {
            if (offsets[index] == 0u)
                continue;
            if (!TcmRead32(Context, offsets[index], &value))
                continue;
        }
        Context->StartTelemetry.post_release_offsets[index] =
            (uint32_t)offsets[index];
        if (After) {
            Context->StartTelemetry.post_release_after[index] =
                (uint32_t)value;
            if ((uint32_t)value !=
                Context->StartTelemetry.post_release_before[index])
                Context->StartTelemetry.post_release_changed |= (1u << index);
        } else {
            Context->StartTelemetry.post_release_before[index] =
                (uint32_t)value;
        }
    }

    Context->StartTelemetry.post_release_sampled |=
        After ? APPLE_BCM_WIFI_POST_RELEASE_AFTER_TAKEN
              : APPLE_BCM_WIFI_POST_RELEASE_BEFORE_TAKEN;
    AppleBcmWifiHwPublishTelemetryAtSite(
        Context, APPLE_BCM_WIFI_PUBLISH_SITE_POST_RELEASE_SAMPLE, TRUE);
    if (After)
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "post-release SRAM diff: changed mask 0x%lx. Zero means the "
               "CA7 never executed with a verified image beneath it -- chase "
               "the signed trailer's acceptance, not the entry point. "
               "Non-zero means it IS running and the shared-info word is the "
               "wrong place to watch\n",
               (ULONG)Context->StartTelemetry.post_release_changed);
}

/* Re-read RAM geometry after the bus-core reset, matching chip.c's ordering. */
static NTSTATUS
AppleBcmWifiHwRefreshRamInfoAfterReset(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    enum apple_bcm_wifi_backplane_detail detail =
        APPLE_BCM_WIFI_BACKPLANE_OK;
    uint32_t refreshedSize = 0;
    uint32_t priorSize = hw->RamSize;
    NTSTATUS status;

    hw->TcmWindowProven = FALSE;
    hw->TcmDecodeProven = FALSE;
    if (hw->SysMemPresent) {
        status = AppleBcmWifiDeriveSysMemRamSize(
            Context, &hw->SysMem, &refreshedSize, &detail);
    } else if (!hw->ArmIsCa7) {
        status = AppleBcmWifiDeriveCr4TcmRamSize(
            Context, &hw->ArmCore, &refreshedSize, &detail);
    } else {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (detail != APPLE_BCM_WIFI_BACKPLANE_OK)
        AppleBcmWifiSetBackplaneDetail(Context, detail);
    if (!NT_SUCCESS(status))
        return status;
    if (refreshedSize == 0u ||
        refreshedSize > APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Context->Bar2Length < hw->RamBase ||
        Context->Bar2Length - hw->RamBase < refreshedSize)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    hw->RamSizeDerived = refreshedSize;
    hw->RamSize = refreshedSize;
    hw->TcmWindowProven = TRUE;
    Context->StartTelemetry.ram_size_derived = refreshedSize;

    if (priorSize != 0u && priorSize != refreshedSize) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "sys_mem RAM size changed across the attach reset: "
               "0x%08lx -> 0x%08lx; using the post-reset measurement\n",
               (ULONG)priorSize, (ULONG)refreshedSize);
    }
    HW_LOG(DPFLTR_INFO_LEVEL,
           "post-reset sys_mem geometry proves TCM [0x%08lx,+0x%08lx) "
           "inside BAR2\n",
           (ULONG)hw->RamBase, (ULONG)hw->RamSize);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmWifiHwSetPassive(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    NTSTATUS status;

    AppleBcmWifiHwClearPmeStatus(Context);

    status = AppleBcmWifiHwSetPassiveCores(Context);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmWifiHwWatchdogReset(Context,
                                         APPLE_BCM_WIFI_WATCHDOG_SLOT_ATTACH);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmWifiHwSetPassiveCores(Context);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleBcmWifiHwRearmSysMemDecoderForD0(Context);
    if (!NT_SUCCESS(status))
        return status;
    /* Immediately after the edge, before ANYTHING else -- including the
     * backplane reads RefreshRamInfoAfterReset does. See the block comment on
     * AppleBcmWifiHwProbeTcmRamBase(). */
    AppleBcmWifiHwProbeTcmRamBase(Context,
                                  APPLE_BCM_WIFI_TCM_PROBE_AFTER_D0_EDGE);
    status = AppleBcmWifiHwRefreshRamInfoAfterReset(Context);
    if (!NT_SUCCESS(status))
        return status;

    HW_LOG(DPFLTR_INFO_LEVEL, "%s",
           "completed native attach reset: passive, watchdog, passive, "
           "non-asserting sys_mem decoder re-arm, post-reset RAM discovery\n");
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * THE CLOCK/POWER DOMAIN SAMPLE (0.40.0.0)
 * ==========================================================================
 *
 * The one bank nothing in this project had ever read. See the block comment
 * on APPLE_BCM_WIFI_PCIE2_CLK_CTL in AppleBcmWifiHardware.h for provenance
 * and for why every access here is structurally incapable of aborting.
 *
 * The PCIe2 register reads deliberately prefer the FIXED BAR0+0x2000 alias:
 * it is a plain MMIO read of a fixed decode with no config-space traffic at
 * all, so sampling immediately before the firmware copy cannot perturb the
 * window state the copy depends on. Before the alias is armed
 * (AppleBcmWifiHwVerifyFixedPcie2Aperture() runs inside
 * AppleBcmWifiHwEnterDownloadState()) the config-0x80 windowed route is used
 * instead -- the same route AppleBcmWifiHwIdentify() already drives dozens of
 * times on every start.
 */
VOID
AppleBcmWifiHwSamplePowerDomain(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                enum apple_bcm_wifi_power_slot Slot)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    uint32_t *clkCtl;
    uint32_t *pwrCtl;
    uint32_t *cfgShadow;
    uint32_t *receipt;
    ULONG value = 0;
    uint32_t flags = 0;

    switch (Slot) {
    case APPLE_BCM_WIFI_POWER_SLOT_PREPARE:
        clkCtl = &Context->StartTelemetry.clk_ctl_prepare;
        pwrCtl = &Context->StartTelemetry.pwr_ctl_prepare;
        cfgShadow = &Context->StartTelemetry.cfg_clk_ctl_st_prepare;
        receipt = &Context->StartTelemetry.power_domain_prepare_valid;
        break;
    case APPLE_BCM_WIFI_POWER_SLOT_D0_PRE:
        clkCtl = &Context->StartTelemetry.clk_ctl_d0_pre;
        pwrCtl = &Context->StartTelemetry.pwr_ctl_d0_pre;
        cfgShadow = &Context->StartTelemetry.cfg_clk_ctl_st_d0_pre;
        receipt = &Context->StartTelemetry.power_domain_d0_pre_valid;
        break;
    case APPLE_BCM_WIFI_POWER_SLOT_D0_POST:
        clkCtl = &Context->StartTelemetry.clk_ctl_d0_post;
        pwrCtl = &Context->StartTelemetry.pwr_ctl_d0_post;
        cfgShadow = &Context->StartTelemetry.cfg_clk_ctl_st_d0_post;
        receipt = &Context->StartTelemetry.power_domain_d0_post_valid;
        break;
    case APPLE_BCM_WIFI_POWER_SLOT_PREDOWNLOAD:
        clkCtl = &Context->StartTelemetry.clk_ctl_predownload;
        pwrCtl = &Context->StartTelemetry.pwr_ctl_predownload;
        cfgShadow = &Context->StartTelemetry.cfg_clk_ctl_st_predownload;
        receipt = &Context->StartTelemetry.power_domain_predownload_valid;
        break;
    default:
        return;
    }

    *clkCtl = 0;
    *pwrCtl = 0;
    *cfgShadow = 0;

    /*
     * config 0xa8 first, and unconditionally: it is the only one of the three
     * that survives the endpoint having stopped claiming its BARs, so a
     * record in which it is the ONLY populated word is itself a diagnosis.
     */
    if (NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_CLK_CTL_ST, &value))) {
        *cfgShadow = (uint32_t)value;
        flags |= APPLE_BCM_WIFI_POWER_DOMAIN_CFG_OK;
    }

    if (hw->Pcie2.base_address == 0) {
        *receipt = flags | APPLE_BCM_WIFI_POWER_DOMAIN_NO_PCIE2;
        return;
    }

    if (hw->FixedPcie2Verified) {
        flags |= APPLE_BCM_WIFI_POWER_DOMAIN_ROUTE_FIXED;
        if (Pcie2Read32Fixed(Context, APPLE_BCM_WIFI_PCIE2_CLK_CTL, &value)) {
            *clkCtl = (uint32_t)value;
            flags |= APPLE_BCM_WIFI_POWER_DOMAIN_CLK_CTL_OK;
        }
        if (Pcie2Read32Fixed(Context, APPLE_BCM_WIFI_PCIE2_PWR_CTL, &value)) {
            *pwrCtl = (uint32_t)value;
            flags |= APPLE_BCM_WIFI_POWER_DOMAIN_PWR_CTL_OK;
        }
    } else {
        flags |= APPLE_BCM_WIFI_POWER_DOMAIN_ROUTE_WINDOWED;
        if (NT_SUCCESS(AppleBcmWifiBackplaneRead32(
                Context, hw->Pcie2.base_address + APPLE_BCM_WIFI_PCIE2_CLK_CTL,
                &value))) {
            *clkCtl = (uint32_t)value;
            flags |= APPLE_BCM_WIFI_POWER_DOMAIN_CLK_CTL_OK;
        }
        if (NT_SUCCESS(AppleBcmWifiBackplaneRead32(
                Context, hw->Pcie2.base_address + APPLE_BCM_WIFI_PCIE2_PWR_CTL,
                &value))) {
            *pwrCtl = (uint32_t)value;
            flags |= APPLE_BCM_WIFI_POWER_DOMAIN_PWR_CTL_OK;
        }
    }

    *receipt = flags;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "power domain slot %u: CLK_CTL=0x%08lx PWR_CTL=0x%08lx "
           "cfg CLK_CTL_ST=0x%08lx (receipt 0x%04lx)\n",
           (ULONG)Slot, (ULONG)*clkCtl, (ULONG)*pwrCtl, (ULONG)*cfgShadow,
           (ULONG)flags);
}

/* ==========================================================================
 * The firmware console
 * ==========================================================================
 *
 * Port of brcmf_pcie_bus_console_init() + brcmf_pcie_bus_console_read()
 * (pcie.c:835-905). Read-only, bounded, and callable at PASSIVE_LEVEL only.
 *
 * The console descriptor is found through the shared block's console_addr
 * word, so it is only locatable once the firmware has published a shared
 * address. When it has not -- which is the failure this is most needed for --
 * the function says exactly that instead of printing nothing, so "no console
 * output" is never ambiguous between "the firmware said nothing" and "the
 * driver could not find the console".
 */
static VOID
AppleBcmWifiDumpFirmwareConsoleEx(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  PCSTR Header)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG consoleBase = 0;
    ULONG bufferAddress = 0;
    ULONG bufferSize = 0;
    ULONG writeIndex = 0;
    ULONG copyLen;
    ULONG startIdx;
    ULONG i;
    PUCHAR rawBuf = NULL;
    char *persistBuf = NULL;
    ULONG persistLen = 0;
    char line[APPLE_BCM_WIFI_CONSOLE_LINE_MAX];
    ULONG lineLength = 0;
    BOOLEAN haveConsole = FALSE;

    if (Header != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        persistBuf = (char *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, 2560u, APPLE_BCM_WIFI_POOL_TAG);
        if (persistBuf != NULL) {
            size_t hlen = 0;
            if (NT_SUCCESS(RtlStringCbLengthA(Header, 512u, &hlen)) && hlen > 0) {
                RtlCopyMemory(persistBuf, Header, hlen);
                persistLen = (ULONG)hlen;
            }
        }
    }

    if (hw->SharedAddress == 0) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "firmware console: unavailable -- the firmware never published "
               "a shared-info address, so its console descriptor cannot be "
               "located. Silence here is the driver's, not the firmware's\n");
        goto Persist;
    }
    if (!TcmRead32(Context,
                   hw->SharedAddress +
                       APPLE_BCM_WIFI_SHARED_CONSOLE_ADDR_OFFSET,
                   &consoleBase) ||
        consoleBase == 0) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "firmware console: the shared block carries no console "
               "descriptor address\n");
        goto Persist;
    }
    if (!TcmRead32(Context,
                   consoleBase + APPLE_BCM_WIFI_CONSOLE_BUFADDR_OFFSET,
                   &bufferAddress) ||
        !TcmRead32(Context,
                   consoleBase + APPLE_BCM_WIFI_CONSOLE_BUFSIZE_OFFSET,
                   &bufferSize) ||
        !TcmRead32(Context,
                   consoleBase + APPLE_BCM_WIFI_CONSOLE_WRITEIDX_OFFSET,
                   &writeIndex)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "firmware console: descriptor at TCM+0x%08lx is outside "
               "BAR2\n",
               consoleBase);
        goto Persist;
    }
    if (bufferAddress == 0 || bufferSize == 0 ||
        bufferSize > APPLE_BCM_WIFI_CONSOLE_MAX_BUFSIZE ||
        writeIndex >= bufferSize ||
        !TcmInRange(Context, bufferAddress, bufferSize)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "firmware console: implausible ring (buf=0x%08lx size=0x%lx "
               "w_idx=0x%lx); refusing to read it\n",
               bufferAddress, bufferSize, writeIndex);
        goto Persist;
    }

    HW_LOG(DPFLTR_ERROR_LEVEL,
           "firmware console at TCM+0x%08lx (%lu bytes, write index %lu) "
           "follows:\n",
           bufferAddress, bufferSize, writeIndex);

    /* Bulk-read the newest <= 2048 bytes ending at writeIndex via TcmCopyOut
     * (at most 2 window moves instead of 4096 byte-by-byte reads). */
    copyLen = bufferSize < 2048u ? bufferSize : 2048u;
    rawBuf = (PUCHAR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, copyLen, APPLE_BCM_WIFI_POOL_TAG);
    if (rawBuf == NULL)
        goto Persist;

    startIdx = (writeIndex + bufferSize - copyLen) % bufferSize;
    if (startIdx + copyLen <= bufferSize) {
        haveConsole = TcmCopyOut(Context, bufferAddress + startIdx, rawBuf,
                                 copyLen);
    } else {
        ULONG firstPart = bufferSize - startIdx;
        ULONG secondPart = copyLen - firstPart;
        haveConsole =
            TcmCopyOut(Context, bufferAddress + startIdx, rawBuf, firstPart) &&
            TcmCopyOut(Context, bufferAddress, rawBuf + firstPart, secondPart);
    }

    if (haveConsole) {
        for (i = 0; i < copyLen; i++) {
            UCHAR ch = rawBuf[i];
            if (ch == '\r' || ch == '\0')
                continue;
            if (persistBuf != NULL && persistLen + 1u < 2560u &&
                (ch == '\n' || (ch >= 0x20u && ch < 0x7fu))) {
                persistBuf[persistLen++] = (char)ch;
            }
            if (ch != '\n' &&
                lineLength < APPLE_BCM_WIFI_CONSOLE_LINE_MAX - 2u) {
                line[lineLength] = (char)ch;
                lineLength++;
                continue;
            }
            line[lineLength] = '\0';
            if (lineLength != 0)
                HW_LOG(DPFLTR_ERROR_LEVEL, "  FWCON: %s\n", line);
            lineLength = 0;
        }
        if (lineLength != 0) {
            line[lineLength] = '\0';
            HW_LOG(DPFLTR_ERROR_LEVEL, "  FWCON: %s\n", line);
        }
    }

    ExFreePoolWithTag(rawBuf, APPLE_BCM_WIFI_POOL_TAG);

Persist:
    if (persistBuf != NULL) {
        if (persistLen > 0 && KeGetCurrentIrql() == PASSIVE_LEVEL) {
            DECLARE_CONST_UNICODE_STRING(valName, L"LastTimeoutConsole");
            DECLARE_CONST_UNICODE_STRING(reattachValName,
                                         L"LastReattachTimeoutConsole");
            WDFKEY key;
            if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
                    WdfGetDriver(), KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
                    &key))) {
                (VOID)WdfRegistryAssignValue(key, &valName, REG_BINARY,
                                             persistLen, persistBuf);
                if (Context->InPlaceReattachPending &&
                    Context->ReattachAttempt <= 1u) {
                    (VOID)WdfRegistryAssignValue(key, &reattachValName,
                                                 REG_BINARY, persistLen,
                                                 persistBuf);
                }
                WdfRegistryClose(key);
            }
        }
        ExFreePoolWithTag(persistBuf, APPLE_BCM_WIFI_POOL_TAG);
    }
}

static VOID
AppleBcmWifiDumpFirmwareConsole(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    AppleBcmWifiDumpFirmwareConsoleEx(Context, NULL);
}

/* The telemetry field must hold the WHOLE verification area, or the read
 * below would silently record a prefix of the bootloader's verdict. Stated at
 * file scope because C_ASSERT expands to a typedef, which /W4 rejects as an
 * unused local one inside a function. */
C_ASSERT(sizeof(((struct apple_bcm_wifi_start_telemetry_v1 *)0)
                    ->firmware_vstatus) == APPLE_BCM_WIFI_VSTATUS_SIZE);

/*
 * ==========================================================================
 * DEVICE LIVENESS, AND WHY EVERY POST-RELEASE BAR ACCESS GOES THROUGH IT.
 * ==========================================================================
 *
 * MEASURED, 2026-08-01, driver 0.13.0.0. After the signed CA7 release the
 * completion poll's first read of the top-of-RAM word took a guest data abort
 * that m1n1 trapped:
 *
 *     ESR = 0x92000010   EC=0x24 DABORT_LOWER, DFSC=0b010000
 *     FAR = 0x5c14dfffc  == Bar2 + 0x4dfffc == RamBase + RamSize - 4
 *
 * DFSC 0x10 is a SYNCHRONOUS EXTERNAL ABORT: the load reached the fabric and
 * was refused. Guarded probes from EL2 at the hold then showed it is not the
 * TCM window and not one register -- it is the whole function:
 *
 *     WIFIPROBE bar0=0xabad1dea tcm_top=0xabad1dea tcm_base=0xabad1dea exc=3
 *     CONTROL   aic=0x00000008 xhc1=0x01100020 usbdart=0x8e311020    exc=0
 *
 * BAR0 and BAR2 both dead, with SoC-internal MMIO in the same context fine.
 *
 * WHAT THAT CHANGES. A settle-and-retry on one register is not a fix for an
 * endpoint that has left the bus. The driver has to (a) stop assuming a BAR
 * read is infallible, and (b) find out whether the function is there BEFORE
 * touching a BAR -- using a cycle type that is terminated by the ROOT COMPLEX
 * rather than by the endpoint. Config space is exactly that: a config read to
 * a function that is gone is completed by the RC as an Unsupported Request
 * and surfaces as all-ones through BUS_INTERFACE_STANDARD, not as an abort.
 *
 * HONEST LIMIT, STATED HERE SO NOBODY OVER-TRUSTS THIS. Config space proves
 * the function is present, decoding memory, and still holding the BAR the OS
 * assigned. It does NOT prove that every address inside that BAR is backed
 * right now. If the failure turns out to be "endpoint is up but has
 * transiently unbacked part of its TCM", this gate will pass and the abort
 * will still happen. That is why the caller ALSO settles first, ALSO probes
 * BAR0 (a core register, far more likely to keep decoding than SRAM) before
 * BAR2, and still fails closed with a named status.
 */
static NTSTATUS
AppleBcmWifiHwFindPciCapability(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                ULONG CapabilityId, PULONG CapabilityOffset)
{
    ULONG value = 0;
    ULONG offset;
    ULONG walked;
    NTSTATUS status;

    *CapabilityOffset = 0;
    status = AppleBcmWifiConfigRead32(
        Context, APPLE_BCM_WIFI_PCI_CFG_CAP_POINTER, &value);
    if (!NT_SUCCESS(status))
        return status;
    if (value == 0xffffffffu)
        return STATUS_DEVICE_NOT_READY;

    offset = value & 0xfcu;
    for (walked = 0; walked < APPLE_BCM_WIFI_PCI_CAP_WALK_MAX && offset >= 0x40u;
         walked++) {
        status = AppleBcmWifiConfigRead32(Context, offset, &value);
        if (!NT_SUCCESS(status))
            return status;
        if (value == 0xffffffffu)
            return STATUS_DEVICE_NOT_READY;
        if ((value & 0xffu) == CapabilityId) {
            *CapabilityOffset = offset;
            return STATUS_SUCCESS;
        }
        offset = (value >> 8) & 0xfcu;
    }
    /* Not found. For the PCI Express capability that is not an error: the
     * link simply does not take part in the liveness verdict. */
    return STATUS_NOT_FOUND;
}

static NTSTATUS
AppleBcmWifiHwFindPcieCapability(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                 PULONG CapabilityOffset)
{
    return AppleBcmWifiHwFindPciCapability(
        Context, APPLE_BCM_WIFI_PCI_CAP_ID_EXPRESS, CapabilityOffset);
}

/*
 * Sample config space and classify. Never touches a BAR. Always fills the
 * telemetry block, including on the paths that refuse, so the record shows
 * the raw register values the verdict was derived from rather than only the
 * verdict.
 */
static uint32_t
AppleBcmWifiHwProbeLiveness(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ULONG vendorDevice = 0xffffffffu;
    ULONG commandStatus = 0xffffffffu;
    ULONG bar2Base = 0;
    ULONG linkStatus = 0;
    ULONG linkCapabilities = 0;
    ULONG capability = 0;
    int linkStatusValid = 0;
    uint32_t verdict;
    NTSTATUS status;

    status = AppleBcmWifiConfigRead32(
        Context, APPLE_BCM_WIFI_PCI_CFG_VENDOR_DEVICE, &vendorDevice);
    if (!NT_SUCCESS(status)) {
        Context->StartTelemetry.firmware_liveness =
            (uint32_t)APPLE_BCM_WIFI_LIVENESS_CONFIG_UNREADABLE;
        return (uint32_t)APPLE_BCM_WIFI_LIVENESS_CONFIG_UNREADABLE;
    }
    (VOID)AppleBcmWifiConfigRead32(
        Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &commandStatus);
    (VOID)AppleBcmWifiConfigRead32(Context, APPLE_BCM_WIFI_PCI_CFG_BAR2,
                                   &bar2Base);

    if (NT_SUCCESS(AppleBcmWifiHwFindPcieCapability(Context, &capability)) &&
        capability != 0) {
        ULONG linkDword = 0;

        if (NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context,
                capability + APPLE_BCM_WIFI_PCIE_CAP_LINK_CONTROL_STATUS,
                &linkDword)) &&
            linkDword != 0xffffffffu) {
            linkStatus = (linkDword >> 16) & 0xffffu;
            linkStatusValid = 1;
        }
        /*
         * Link Capabilities, because Link Status bit 13 is only DEFINED when
         * capabilities bit 20 (DLL Link Active Reporting Capable) is set.
         * MEASURED 2026-08-03 on this unit: status bit 13 reads 0 while the
         * function answers config space perfectly -- see the classifier's
         * contract in AppleBcmWifiCore.h. A failed read leaves 0, which
         * takes the link out of the verdict, the fail-open direction the
         * config-space evidence itself justifies.
         */
        (VOID)AppleBcmWifiConfigRead32(
            Context, capability + APPLE_BCM_WIFI_PCIE_CAP_LINK_CAPABILITIES,
            &linkCapabilities);
        if (linkCapabilities == 0xffffffffu)
            linkCapabilities = 0;
    }

    verdict = AppleBcmWifiClassifyDeviceLiveness(
        vendorDevice, commandStatus, bar2Base,
        (uint32_t)(Context->Bar2Physical.LowPart), linkStatus,
        linkStatusValid, (uint32_t)linkCapabilities);

    Context->StartTelemetry.firmware_liveness = verdict;
    Context->StartTelemetry.firmware_config_vendor_device =
        (uint32_t)vendorDevice;
    Context->StartTelemetry.firmware_config_command_status =
        (uint32_t)commandStatus;
    Context->StartTelemetry.firmware_config_bar2_base = (uint32_t)bar2Base;
    Context->StartTelemetry.firmware_link_status = (uint32_t)linkStatus;
    return verdict;
}


/*
 * The firmware's "I am alive" signal, read through the FIXED BAR0 PCIe2
 * aperture (BAR0 + 0x2000, m1n1 trace_wlan.py:547-560) -- no config-0x80
 * window involved, so this works whatever the window is pointing at.
 *
 * WHY THIS IS NOW THE GATE ON READING TCM AT ALL. MEASURED 2026-08-01: after
 * the signed CA7 release the endpoint TARGET-ABORTS reads of the top of SRAM
 * while remaining fully alive on the bus (see
 * APPLE_BCM_WIFI_LIVENESS_TCM_UNBACKED). An external abort cannot be caught,
 * so the only defence is positive evidence BEFORE the read -- and the only
 * evidence available that does not itself require touching TCM is the PCIe2
 * mailbox, which lives in a core register block that stayed alive throughout
 * (the 0.14.0.0 ladder proved BAR0 answers while BAR2's top does not: the
 * ChipCommon probe succeeded on the very iteration whose TCM read aborted).
 *
 * This is also why drivers/AppleBcmWifi/README.md step 1 says
 * "Install MSI before starting firmware" -- the part signals when it is up,
 * and that signal is meant to be waited on rather than raced.
 *
 * Returns 0xffffffff when the aperture is not reachable, which the caller
 * treats as "no evidence", never as "signal present".
 */
static ULONG
AppleBcmWifiHwProbeMailbox(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    const ULONG offset = APPLE_BCM_WIFI_PHYS_BAR0_PCIE2_OFFSET +
                         Context->Hardware.Reg.MailboxInt;
    ULONG value;

    if (Context->Bar0 == NULL || Context->Hardware.Reg.MailboxInt == 0 ||
        Context->Bar0Length < sizeof(ULONG) ||
        offset > Context->Bar0Length - sizeof(ULONG))
        return 0xffffffffu;
    value = HwRead32(Context, Context->Bar0, offset);
    Context->StartTelemetry.firmware_mailbox_probe = (uint32_t)value;
    return value;
}

/*
 * The service Parameters key, read-only, one ULONG.
 *
 * WHY THIS EXISTS AT ALL, and it is not a style preference: the TCM aperture
 * sizing quirk cost THREE BUILDS AND THREE BOOTS to convict, because every
 * A/B needed a rebuild and a deploy. One registry value turns that into two
 * boots with no rebuild, and lets the operator bisect without the driver
 * author in the loop. Any future change with this shape -- "upstream does X,
 * we have never done X, X touches the bus" -- should ship with one of these
 * from the start.
 */
static ULONG
AppleBcmWifiHwReadParameterUlong(PCWSTR Name, ULONG Default)
{
    UNICODE_STRING valueName;
    WDFKEY key;
    ULONG value = Default;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return Default;
    RtlInitUnicodeString(&valueName, Name);
    if (!NT_SUCCESS(WdfRegistryQueryULong(key, &valueName, &value)))
        value = Default;
    WdfRegistryClose(key);
    return value;
}

/*
 * The service Parameters key, read-only, one REG_BINARY value of an EXACT
 * length (0.67.0.0, for FwSeedOverride).
 *
 * Three outcomes, deliberately separated so a knob can never be half in
 * force: ABSENT (return 0, *Malformed 0 -- the default path, silently),
 * PRESENT AND EXACT (Buffer filled, return 1), PRESENT AND WRONG (wrong type
 * or length: return 0, *Malformed 1, and the caller records it). The
 * FwUpTimeoutMs receipt exists because a knob believed set and not in force
 * once cost a measurement; this helper makes that state impossible to miss.
 */
static int
AppleBcmWifiHwReadParameterBinaryExact(PCWSTR Name, PUCHAR Buffer,
                                       ULONG Length, PULONG Malformed)
{
    UNICODE_STRING valueName;
    WDFKEY key;
    ULONG lengthQueried = 0;
    ULONG valueType = REG_NONE;
    NTSTATUS status;

    *Malformed = 0;
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return 0;
    RtlInitUnicodeString(&valueName, Name);
    status = WdfRegistryQueryValue(key, &valueName, Length, Buffer,
                                   &lengthQueried, &valueType);
    WdfRegistryClose(key);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND)
        return 0;
    if (!NT_SUCCESS(status) || valueType != REG_BINARY ||
        lengthQueried != Length) {
        *Malformed = 1;
        return 0;
    }
    return 1;
}

/*
 * A breadcrumb that survives a device restart.
 *
 * The sizing quirk's damage does NOT show up in the pass that runs it: within
 * one PrepareHardware the order is HwIdentify -> ... -> download -> quirk, so
 * identify has already succeeded by the time the quirk executes. The abort
 * appears on the NEXT start, when PnP retries and HwIdentify's sys_mem check
 * reads the windowed BAR0 page that is now refusing. That is why the 0.20/
 * 0.21 stack showed AppleBcmWifiHwStop between identify and the fault: it is
 * the second attempt, after the first one's teardown.
 *
 * Cross-boot attribution therefore needs cross-boot state, and the same
 * Parameters key the add-device breadcrumb already uses is the natural place.
 */
static VOID
AppleBcmWifiHwWriteParameterUlong(PCWSTR Name, ULONG Value)
{
    UNICODE_STRING valueName;
    WDFKEY key;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    RtlInitUnicodeString(&valueName, Name);
    (VOID)WdfRegistryAssignULong(key, &valueName, Value);
    WdfRegistryClose(key);
}

/*
 * READ REG_BAR2_CONFIG WITHOUT WRITING ANYTHING.
 *
 * This is the "validate the aperture without touching it" the operator asked
 * for, and it is possible because the PCIe2 core's indirect config path is
 * reachable through the FIXED BAR0 +0x2000 aperture, which has answered in
 * every state ever observed -- including while BAR2 was entirely dead and
 * while the windowed BAR0 page was refusing.
 *
 * Only CONFIGADDR is written (selecting which internal register to expose),
 * and only CONFIGDATA is read. The WRITE-BACK to CONFIGDATA -- the part that
 * makes brcmf_pcie_attach()'s quirk a quirk -- is deliberately not done here.
 * The 0.22.0.0 boot is what licenses this: the quirk was OFF, neither
 * CONFIGADDR nor CONFIGDATA was touched, and the fault reproduced exactly, so
 * this register path is not implicated in the damage.
 *
 * It costs nothing and it is the only aperture evidence available that
 * involves no BAR2 transaction at all.
 */
static VOID
AppleBcmWifiHwReadBar2ConfigReadOnly(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    const ULONG configAddr = APPLE_BCM_WIFI_PHYS_BAR0_PCIE2_OFFSET +
                             APPLE_BCM_WIFI_PCIE2_CONFIGADDR;
    const ULONG configData = APPLE_BCM_WIFI_PHYS_BAR0_PCIE2_OFFSET +
                             APPLE_BCM_WIFI_PCIE2_CONFIGDATA;

    if (Context->Bar0 == NULL ||
        Context->Bar0Length < configData + sizeof(ULONG))
        return;
    /*
     * THE WHOLE DESCRIPTOR, NOT ONE DWORD (0.27.0.0). brcmfmac names 0x4E0 as
     * REG_BAR2_CONFIG and 0x4F4 as REG_BAR3_CONFIG (pcie.c:281-282) -- five
     * dwords apart -- so 0x4E0 is the first word of a per-BAR block and not a
     * scalar. Whatever field sizes this aperture lives somewhere in
     * [0x4E0,0x4F4); reading only the first word and reasoning about it is
     * how nine boots produced one number that explained nothing. Eight reads
     * cost nothing and make BAR3's block a free control: a size field should
     * read DIFFERENTLY there.
     */
    {
        ULONG index;

        for (index = 0; index < APPLE_BCM_WIFI_BAR_CONFIG_BLOCK_WORDS;
             index++) {
            HwWrite32(Context, Context->Bar0, configAddr,
                      APPLE_BCM_WIFI_PCIE2_CFGREG_BAR2_CONFIG + index * 4u);
            KeMemoryBarrier();
            Context->StartTelemetry.bar_config_indirect[index] =
                (uint32_t)HwRead32(Context, Context->Bar0, configData);
        }
    }
    Context->StartTelemetry.firmware_bar2_config_before =
        Context->StartTelemetry.bar_config_indirect[0];
    HW_LOG(DPFLTR_INFO_LEVEL,
           "REG_BAR2_CONFIG block (PCIe2 indirect 0x4e0..0x4fc), READ ONLY, no "
           "write-back: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx "
           "(index 0 is BAR2_CONFIG, index 5 is BAR3_CONFIG)\n",
           (ULONG)Context->StartTelemetry.bar_config_indirect[0],
           (ULONG)Context->StartTelemetry.bar_config_indirect[1],
           (ULONG)Context->StartTelemetry.bar_config_indirect[2],
           (ULONG)Context->StartTelemetry.bar_config_indirect[3],
           (ULONG)Context->StartTelemetry.bar_config_indirect[4],
           (ULONG)Context->StartTelemetry.bar_config_indirect[5],
           (ULONG)Context->StartTelemetry.bar_config_indirect[6],
           (ULONG)Context->StartTelemetry.bar_config_indirect[7]);
}

/*
 * The same eight registers straight out of EXTENDED config space, plus the
 * comparison. Fail-soft per dword: a platform that does not serve extended
 * config returns a short read, which is a fact about the ROOT COMPLEX and not
 * about this device, so that dword's _ok bit stays clear and nothing else
 * changes.
 */
static VOID
AppleBcmWifiHwReadBarConfigBlockExt(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ULONG index;
    uint32_t okMask = 0;
    uint32_t agree = 1;

    for (index = 0; index < APPLE_BCM_WIFI_BAR_CONFIG_BLOCK_WORDS; index++) {
        ULONG value = 0;

        if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_EXT_BAR2_CONFIG + index * 4u,
                &value)))
            continue;
        Context->StartTelemetry.bar_config_ext[index] = (uint32_t)value;
        okMask |= (uint32_t)(1u << index);
        if ((uint32_t)value !=
            Context->StartTelemetry.bar_config_indirect[index])
            agree = 0;
    }
    Context->StartTelemetry.bar_config_ext_ok = okMask;
    Context->StartTelemetry.bar_config_paths_agree = okMask == 0u ? 0u : agree;
    Context->StartTelemetry.tcm_bar2_config_ext =
        Context->StartTelemetry.bar_config_ext[0];
    Context->StartTelemetry.tcm_bar2_config_ext_ok = (okMask & 1u) ? 1u : 0u;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "REG_BAR2_CONFIG block from EXTENDED config 0x4e0..0x4fc: %08lx "
           "%08lx %08lx %08lx %08lx %08lx %08lx %08lx (served mask 0x%02lx, "
           "%s the PCIe2 indirect path)\n",
           (ULONG)Context->StartTelemetry.bar_config_ext[0],
           (ULONG)Context->StartTelemetry.bar_config_ext[1],
           (ULONG)Context->StartTelemetry.bar_config_ext[2],
           (ULONG)Context->StartTelemetry.bar_config_ext[3],
           (ULONG)Context->StartTelemetry.bar_config_ext[4],
           (ULONG)Context->StartTelemetry.bar_config_ext[5],
           (ULONG)Context->StartTelemetry.bar_config_ext[6],
           (ULONG)Context->StartTelemetry.bar_config_ext[7], (ULONG)okMask,
           Context->StartTelemetry.bar_config_paths_agree ? "AGREES with"
                                                          : "DISAGREES with");
}

/*
 * Re-trigger the TCM aperture's sizing logic: brcmf_pcie_attach()
 * (pcie.c:812-824), "BAR1 window may not be sized properly".
 *
 * Uses the config-0x80 WINDOWED PCIe2 core path, exactly as
 * brcmf_pcie_attach() does. The fixed BAR0 +0x2000 alias is proven to expose
 * the ordinary PCIe2 registers and remains the fast steady-state
 * mailbox/doorbell path, but a live 0.34 start measured that its indirect
 * CONFIGADDR/CONFIGDATA write-back does not trigger the BAR sizing side
 * effect: the transaction completed with value 0x19 and BAR2 still aborted at
 * the first byte beyond the 2 MiB decode. Register-value equivalence is not
 * side-effect equivalence.
 *
 * The write-back is deliberately the value just read. This is not a
 * configuration change and no constant is invented -- it is the core being
 * asked to re-evaluate a register it already holds.
 */
static NTSTATUS
AppleBcmWifiHwSizeNativeTcmAperture(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG pageOffset = 0;
    ULONG value;
    NTSTATUS status;

    /*
     * This is brcmf_pcie_attach()'s unconditional BCM4388 BAR1/TCM sizing
     * transaction, in the same order and with the same value semantics:
     *
     *   CONFIGADDR <- REG_BAR2_CONFIG (0x4e0)
     *   value       <- CONFIGDATA        (read only; see 0.42.0.0 below)
     *
     * A cold 0.33 start proved why the write-back is load-bearing: the BAR2
     * resource was assigned and accepted the complete posted image copy, but
     * the first read at BAR2 + RamBase synchronously external-aborted. A warm
     * retry inherited a sized aperture and completed the same readback. The
     * upstream attach step must therefore be part of the native contract, not
     * an optional registry-controlled diagnostic.
     *
     * The core selection is load-bearing. Candidate 0.34 issued these three
     * operations through the fixed +0x2000 alias; telemetry proved the read
     * returned 0x19 and the write-back executed, but the first subsequent
     * read at BAR2+0x200000 synchronously external-aborted. Therefore select
     * the PCIe2 core through config 0x80 and issue the three plain BAR0
     * accesses through that selected page, matching upstream's bus path as
     * well as its value and order.
     */
    if (!Context->Hardware.FixedPcie2Verified)
        return STATUS_INVALID_DEVICE_STATE;
    if (hw->Pcie2WindowLatched || KeGetCurrentIrql() > PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    status = AppleBcmWifiSelectBackplaneWindow(
        Context, hw->Pcie2.base_address, &pageOffset);
    if (!NT_SUCCESS(status))
        return status;
    if (pageOffset != 0u ||
        Context->Bar0Length < APPLE_BCM_WIFI_PCIE2_CONFIGDATA + sizeof(ULONG))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    HwWrite32(Context, Context->Bar0, pageOffset + APPLE_BCM_WIFI_PCIE2_CONFIGADDR,
              APPLE_BCM_WIFI_PCIE2_CFGREG_BAR2_CONFIG);
    value = HwRead32(Context, Context->Bar0,
                     pageOffset + APPLE_BCM_WIFI_PCIE2_CONFIGDATA);

    Context->StartTelemetry.tcm_native_size_value = (uint32_t)value;
    Context->StartTelemetry.tcm_native_size_windowed_core = 1u;
    Context->StartTelemetry.firmware_bar2_config_before = (uint32_t)value;

    /*
     * ==================================================================
     * THE WRITE-BACK IS GONE (0.42.0.0). READ-ONLY FROM HERE.
     * ==================================================================
     *
     * There used to be a HwWrite32() of `value` straight back into
     * CONFIGDATA here -- brcmf_pcie_attach()'s REG_BAR2_CONFIG write-back,
     * carried since 0.34.0.0 and described in the changelog as "mandatory".
     *
     * It was already falsified three independent ways as UNNECESSARY (0.34
     * and 0.35 live telemetry; clean silicon, where the aperture opens on the
     * sys_mem edge without it; and the audit). What was never tested is
     * whether it is HARMFUL, because nothing had ever run it in the
     * post-edge state -- in m1n1 the aperture was opened by the edge and read
     * immediately, with nothing in between.
     *
     * MEASURED 2026-08-06, driver 0.41, generation 26: the edge completed
     * (d0_sys_mem_edge_performed 1), all 23 sys_mem bank descriptors read
     * back over the backplane, the TCM window was derived from them
     * (0x200000 + 0x2e0000) and decode was proven -- and then the first BAR2
     * access still took an external abort. So the aperture is opened by the
     * edge and closed again before it is used, and this is the ONLY write to
     * a BAR2-decode register anywhere in that gap.
     *
     * A write that is known-unnecessary and is the sole suspect for the
     * failure does not get to stay on the strength of an upstream comment.
     * The read is kept, because the value it captures is genuine telemetry.
     */
    Context->StartTelemetry.tcm_native_size_applied = 0u;
    Context->StartTelemetry.firmware_bar2_config_after = (uint32_t)value;
    Context->StartTelemetry.firmware_sizing_quirk_ran = 0u;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "read REG_BAR2_CONFIG = 0x%08lx through the window-selected PCIe2 "
           "core; the write-back is NOT issued (0.42.0.0: unnecessary by "
           "three measurements, and the only BAR2-decode write between the "
           "sys_mem edge and the first TCM access)\n",
           value);
    return STATUS_SUCCESS;
}

/* Defined below; the aperture probe needs it before its definition. */
static VOID
AppleBcmWifiHwClearLatchedPciErrors(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context);

/*
 * ==========================================================================
 * RECORD THE WHOLE BAR2 DECISION BEFORE TAKING IT.
 * ==========================================================================
 *
 * Everything here is already in the driver's hands or costs one config-space
 * read, which is terminated by the root complex and cannot fault. Nothing
 * here touches BAR2. It runs unconditionally, before any aperture gate, so
 * the record is identical whether the driver goes on to refuse or to
 * proceed -- which is what makes the two comparable across boots.
 *
 * The four values the BAR2 question has been argued over for nine boots:
 *
 *   tcm_granted_length   what the PnP arbiter actually gave us
 *   tcm_cfg_bar2_window  what config 0x84 reads on THIS function
 *   tcm_window_base/_length   the window the driver computed
 *   tcm_first_write_offset / _address   where the first store would land
 *
 * The last one is the one that could not be obtained before without risking
 * the store, and it is obtained here by arithmetic:
 * bar2_physical_address + RamBase. tcm_first_write_performed is cleared here
 * and set to 1 only after the image copy has actually returned -- see the
 * receipt in AppleBcmWifiHwDownloadFirmware(). Until 0.47.0.0 the setting
 * side did not exist at all and this field read 0 on every record ever
 * taken, which was then read as proof that no store had been issued.
 */
static VOID
AppleBcmWifiHwRecordTcmPlan(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG bar2Window = 0;

    Context->StartTelemetry.tcm_granted_length = (uint32_t)Context->Bar2Length;
    Context->StartTelemetry.tcm_window_base = hw->RamBase;
    Context->StartTelemetry.tcm_window_length = hw->RamSize;
    Context->StartTelemetry.tcm_first_write_offset = hw->RamBase;
    Context->StartTelemetry.tcm_first_write_address =
        (uint64_t)Context->Bar2Physical.QuadPart + (uint64_t)hw->RamBase;
    Context->StartTelemetry.tcm_first_write_performed = 0u;
    Context->StartTelemetry.tcm_decode_proven =
        hw->TcmDecodeProven ? 1u : 0u;
    /*
     * The one arithmetic question the granted length alone can answer, asked
     * as a subtraction so it cannot overflow whatever RamBase is: does a
     * single 32-bit store at RamBase fit inside the aperture the OS granted?
     * A zero here means the driver's window does not even fit the resource
     * list, which is decidable with no bus access of any kind.
     */
    Context->StartTelemetry.tcm_first_write_within_grant =
        (Context->Bar2Length >= sizeof(ULONG) &&
         hw->RamBase <= Context->Bar2Length - sizeof(ULONG))
            ? 1u
            : 0u;

    /* Unchanged from 0.23.0.0 on purpose: a config read that FAILS records 0,
     * a config read that SUCCEEDS records the word even if it is all-ones
     * (which means the function has left the bus, a different diagnosis). The
     * v9 field keeps exactly the meaning a v9 decoder expects; the new field
     * carries the same value under its own name. */
    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_BAR2_WINDOW, &bar2Window)))
        bar2Window = 0;
    Context->StartTelemetry.tcm_cfg_bar2_window = (uint32_t)bar2Window;
    Context->StartTelemetry.firmware_bar2_window_at_download =
        (uint32_t)bar2Window;
    Context->StartTelemetry.tcm_gate =
        (uint32_t)APPLE_BCM_WIFI_TCM_GATE_PLAN_RECORDED;

    /*
     * The rest of the Broadcom vendor window set, and the endpoint's own
     * BAR2 sizing register, read HERE rather than at the pre-release snapshot
     * -- because the driver now refuses long before the CA7 release, so the
     * snapshot never runs and the v9 fields are permanently zero.
     *
     * Every one of these is a PCI config-space read: terminated by the root
     * complex, not by the endpoint's BAR decoder, so none of them can abort
     * and -- the property that actually matters after 2026-08-01 -- none of
     * them can fail to complete. This is the entire safe observation budget
     * available from inside Windows, so it is spent in full, unconditionally,
     * on every start.
     */
    {
        ULONG value = 0;

        if (NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_BAR0_WINDOW1, &value)))
            Context->StartTelemetry.tcm_cfg_bar0_window1 = (uint32_t)value;
        if (NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_BAR0_WINDOW2, &value)))
            Context->StartTelemetry.tcm_cfg_bar0_window2 = (uint32_t)value;
        if (NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_BAR0_CORE2_WINDOW1, &value)))
            Context->StartTelemetry.tcm_cfg_core2_window1 = (uint32_t)value;
        if (NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_BAR0_CORE2_WINDOW2, &value)))
            Context->StartTelemetry.tcm_cfg_core2_window2 = (uint32_t)value;
        if (NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_SUBSYSTEM_CONTROL, &value)))
            Context->StartTelemetry.tcm_cfg_subsystem_control =
                (uint32_t)value;

        /*
         * REG_BAR2_CONFIG straight out of EXTENDED config space, as a second
         * opinion on the value the PCIe2 indirect path reports. Fail-soft on
         * purpose: a platform that does not serve extended config returns a
         * short read, which is a fact about the ROOT COMPLEX and not about
         * this device, so it is recorded as _ok = 0 and nothing else changes.
         */
        value = 0;
        if (NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_EXT_BAR2_CONFIG, &value))) {
            Context->StartTelemetry.tcm_bar2_config_ext = (uint32_t)value;
            Context->StartTelemetry.tcm_bar2_config_ext_ok = 1u;
        }

        /*
         * THE THREE READS THAT SAY WHETHER ANY BAR2 CONCLUSION MEANS ANYTHING
         * (0.27.0.0).
         *
         * Every argument in this file about what BAR2 decodes silently assumes
         * that BAR2 is still assigned where Windows put it and that memory
         * decode is on. Neither has ever been checked at the decision point,
         * and both are one config read away. A BAR2 base of 0 or 0xffffffff,
         * or a Command register without bit 1, would invalidate the entire
         * aperture discussion -- and would explain a "whole aperture dead at
         * once" measurement far more simply than a lost window.
         *
         * Status (the high half of 0x04) is the endpoint's own error latch:
         * bit 27 Signaled Target Abort, bit 29 Received Target Abort, bit 31
         * Detected Parity Error. It is read here, before anything this start
         * does, so an abort latched by a PREVIOUS owner is distinguishable
         * from one this driver caused.
         */
        value = 0;
        if (NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_BAR2, &value)))
            Context->StartTelemetry.cfg_bar2_base_lo = (uint32_t)value;
        value = 0;
        if (NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_BAR2 + 4u, &value)))
            Context->StartTelemetry.cfg_bar2_base_hi = (uint32_t)value;
        value = 0;
        if (NT_SUCCESS(AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &value)))
            Context->StartTelemetry.cfg_command_status_at_plan =
                (uint32_t)value;
    }
    Context->StartTelemetry.tcm_fn1_reference_window =
        APPLE_BCM_WIFI_FN1_BAR2_WINDOW_REFERENCE;

    /*
     * THE SECOND ROUTE'S PLAN, RECORDED WHETHER OR NOT IT IS TAKEN.
     *
     * Same discipline as the BAR2 plan above and for the same reason: the boot
     * that arms the probe must never also be the boot that discovers the plan
     * was malformed. With TcmBackplaneRoute unset -- the shipped default --
     * this is the ONLY thing the backplane route does, and it costs no bus
     * transaction of any kind.
     *
     * The high address is planned, not the low one, because it is the strictly
     * harder of the two: it is the one the RAM-window rule can reject and the
     * one whose backplane address can wrap 32 bits. If it plans, the low one
     * does too.
     */
    {
        uint32_t lowAddress = 0;
        uint32_t highAddress = 0;
        enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_UNMAPPED;

        Context->StartTelemetry.tcm_backplane_base =
            (uint32_t)hw->TcmBackplaneBase;
        Context->StartTelemetry.tcm_backend = (uint32_t)hw->TcmBackend;
        (VOID)AppleBcmWifiPlanTcmBackplaneAccess(
            (uint32_t)hw->TcmBackplaneBase, hw->RamBase, hw->RamSize,
            hw->RamBase, (uint32_t)sizeof(ULONG), &lowAddress, NULL);
        if (hw->RamSize >= sizeof(ULONG))
            (VOID)AppleBcmWifiPlanTcmBackplaneAccess(
                (uint32_t)hw->TcmBackplaneBase, hw->RamBase, hw->RamSize,
                hw->RamBase + hw->RamSize - (uint32_t)sizeof(ULONG),
                (uint32_t)sizeof(ULONG), &highAddress, &verdict);
        Context->StartTelemetry.tcm_backplane_low_address = lowAddress;
        Context->StartTelemetry.tcm_backplane_high_address = highAddress;
        Context->StartTelemetry.tcm_backplane_plan_verdict = (uint32_t)verdict;

        /*
         * DOES THE CHIP AGREE? Asked here because this is the first point at
         * which the backplane base, RamBase and RamSize are all known, and
         * answered entirely from the EROM snapshot already in host memory --
         * no transaction of any kind.
         *
         * A hit means the endpoint's own enumeration table publishes a slave
         * region that wholly contains the window the route would write to.
         * That is not corroboration from another driver's source tree; it is
         * this die describing itself.
         */
        if (lowAddress != 0 && hw->RamSize != 0) {
            struct apple_bcm_wifi_erom_region ram;

            if (AppleBcmWifiEromFindRegionContaining(&Context->Erom,
                                                     lowAddress, hw->RamSize,
                                                     &ram)) {
                Context->StartTelemetry.erom_ram_region_found = 1u;
                Context->StartTelemetry.erom_ram_region_base = ram.base;
                Context->StartTelemetry.erom_ram_region_size = ram.size;
                Context->StartTelemetry.erom_ram_region_core =
                    (uint32_t)ram.core_id;
                HW_LOG(DPFLTR_ERROR_LEVEL,
                       "THE EROM CONFIRMS THE BACKPLANE ROUTE'S TARGET: the "
                       "window [0x%08lx,0x%08lx) lies wholly inside the slave "
                       "region [0x%08lx,0x%08lx) that core 0x%03x publishes. "
                       "TCM offset 0x%08lx really is backplane 0x%08lx on "
                       "this die\n",
                       lowAddress, lowAddress + hw->RamSize, ram.base,
                       ram.base + ram.size, (unsigned)ram.core_id,
                       hw->RamBase, lowAddress);
            } else {
                HW_LOG(DPFLTR_ERROR_LEVEL,
                       "THE EROM DOES NOT CONFIRM THE BACKPLANE ROUTE: no "
                       "enumerated slave region contains "
                       "[0x%08lx,0x%08lx). The largest non-register slave "
                       "region is [0x%08lx,+0x%lx) -- if the route is to be "
                       "armed at all, %ws should be set so that RamBase "
                       "lands inside it\n",
                       lowAddress, lowAddress + hw->RamSize,
                       (ULONG)Context->StartTelemetry.erom_largest_slave_base,
                       (ULONG)Context->StartTelemetry.erom_largest_slave_size,
                       APPLE_BCM_WIFI_REG_BACKPLANE_BASE);
            }
        }
    }

    HW_LOG(DPFLTR_ERROR_LEVEL,
           "TCM APERTURE DECISION, recorded before any BAR2 transaction: "
           "granted BAR2 length 0x%lx at physical 0x%llx; config 0x84 "
           "(BAR2_WINDOW) = 0x%08lx; computed window [0x%08lx,0x%08lx) "
           "(base = m1n1 SRAM_BASE, size derived from the sys_mem core); the "
           "first store the download would issue is BAR2+0x%08lx = physical "
           "0x%llx, and it %s the granted length. NOTHING HAS BEEN WRITTEN\n",
           Context->Bar2Length,
           (unsigned long long)Context->Bar2Physical.QuadPart, bar2Window,
           hw->RamBase, hw->RamBase + hw->RamSize, hw->RamBase,
           (unsigned long long)
               Context->StartTelemetry.tcm_first_write_address,
           Context->StartTelemetry.tcm_first_write_within_grant
               ? "is inside"
               : "RUNS PAST");

    if (bar2Window == 0 || bar2Window == 0xffffffffu) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "the Wi-Fi function's BAR2_WINDOW (config 0x84) reads "
               "0x%08lx. brcmfmac never programs this register at all, so "
               "this is not by itself the diagnosis. Bluetooth's fn1 reads "
               "0x19000000 and, with it, PROVABLY reads its own BAR2 at "
               "+0x400454 (its record shows stage 21, TransportReady) -- so "
               "the aperture reaches wherever 0x84 points it and fn0's is "
               "simply unset. That value is still fn1's, and writing it to "
               "fn0 was measured to stop the decode exactly at RamBase, so it "
               "is NOT copied\n",
               bar2Window);
    }
}



/*
 * ==========================================================================
 * THE TCM APERTURE GATE. IT NO LONGER PROBES, AND IT NEVER WILL AGAIN.
 * ==========================================================================
 *
 * WHAT THIS USED TO BE, AND WHY IT IS GONE (0.25.0.0).
 *
 * Up to 0.24.0.0 this function could, behind a registry knob, issue two
 * single-word POSTED writes into BAR2 -- at RamBase and at the last word of
 * the RAM window -- and then read PCI Status back through config space to see
 * whether the endpoint had latched an abort. The argument was that a posted
 * write cannot fault, so the test risks nothing.
 *
 * MEASURED 2026-08-01, and the argument is REFUTED: with the knob set, THE
 * MACHINE HUNG -- AppleBcmWifi alone in StartPending, no fault code, no
 * bugcheck, no progress, until a power cycle. With the knob absent, the same
 * driver on the same devnode refused cleanly with 0xC00000A3 and left a
 * usable desktop. The full reasoning is on
 * APPLE_BCM_WIFI_REG_APERTURE_PROBE in AppleBcmWifiHardware.h; the short
 * version is that "cannot fault" is a claim about error reporting, not about
 * forward progress, and a transaction with neither an error path nor a
 * completion path wedges the core that issued it.
 *
 * SO THE SAFETY PROPERTY WAS RESTATED. It is not "cannot fault". It is
 * CANNOT FAIL TO COMPLETE, and only transactions terminated by the ROOT
 * COMPLEX rather than by the endpoint's BAR decoder have it: PCI config
 * space (including extended config), and the FIXED BAR0 aperture, which has
 * answered in every state ever observed on this part. Every access this
 * function now makes is in that set. It makes NO BAR2 access of any kind, at
 * any offset, in any direction -- and neither does anything else this driver
 * does, because nothing can now set TcmDecodeProven.
 *
 * WHAT IT DOES INSTEAD: it collects, from config space alone, the complete
 * set of registers that determine what BAR2 decodes, and refuses. That turns
 * every future boot into a free observation instead of a gamble.
 *
 * WHAT THE 0.24.0.0 RECORD ALREADY SETTLED, so nobody re-derives it:
 *
 *   granted BAR2 length 0x1000000, window [0x200000,0x4e0000)
 *   => window end 0x4e0000 <= grant 0x1000000
 *
 * THE GRANTED LENGTH WAS NEVER THE CONSTRAINT. "The arbiter starved us" is
 * dead. The cliff is inside the endpoint, and the register that moves it is
 * config 0x84.
 *
 * AND THE SIBLING FUNCTION IS THE PROOF THAT IT CAN BE MOVED -- MEASURED,
 * NOT INFERRED. On this exact silicon, hci_bcm4377.c's BCM4388 variant writes
 * config 0x84 = 0x19000000 (BCM4377_PCIECFG_BAR2_WINDOW_DEFAULT,
 * unconditional in bcm4377_init_cfg()) and then dereferences BAR2 at
 * bar2_offset + BCM4377_BAR2_BOOTSTAGE = 0x200000 + 0x200454 = BAR2+0x400454
 * (hci_bcm4377.c:2515, :78, :843) -- FOUR MEGABYTES in, twice as deep as our
 * RamBase. Our own port carries the same arithmetic (AppleBcmBluetooth.h:
 * 50-58, AppleBcmBluetoothCore.c:254).
 *
 * AND IT GOT THERE ON THIS MACHINE. AppleBcmBluetooth's live record reads
 * magic "ABBT", stage 21 = AppleBcmBtStageTransportReady, status 0. Stage 21
 * is the LAST stage in the enum and every stage from FirmwareBooted (13)
 * onward requires those BAR2 reads. So BAR2 above RamBase is not a
 * hypothesis about this endpoint -- a function on it has already done it.
 *
 * The live question is therefore no longer "does BAR2 decode above RamBase".
 * It is "what is the CORRECT window value for fn0, and who writes it", and
 * that is answerable with config-space transactions that cannot wedge. It is
 * NOT answered here, because answering it means WRITING 0x84, and this build
 * ships no new write of any kind. See the note in AppleBcmWifiHardware.h.
 */
static NTSTATUS
AppleBcmWifiHwProbeTcmAperture(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    struct apple_bcm_wifi_tcm_bounds bounds;
    enum apple_bcm_wifi_tcm_backend backend;
    BOOLEAN backplaneRoute;

    Context->StartTelemetry.firmware_aperture_probe_enabled =
        AppleBcmWifiHwReadParameterUlong(APPLE_BCM_WIFI_REG_APERTURE_PROBE,
                                         0u);
    /*
     * ==================================================================
     * TcmBackplaneRoute IS A REAL SELECTOR AGAIN, AND IT DEFAULTS ON.
     * ==================================================================
     *
     * MEASURED 2026-08-06 in m1n1, after the sys_mem edge, both directions:
     * a word written through the BAR0 4 KiB window is visible through BAR2,
     * and a word written through BAR2 is visible through the window. Same
     * memory, two coherent paths.
     *
     * The backplane route never issues a BAR2 transaction. BAR2 is the only
     * thing that has ever taken this machine down -- eleven times -- so with
     * a working alternative in hand the default flips: the download goes
     * through the window, and direct BAR2 becomes the opt-in.
     *
     * Set TcmBackplaneRoute = 0 to take the direct BAR2 route instead (which
     * then still honours TcmDirectArmed and runs the three-point bisect).
     */
    backplaneRoute = AppleBcmWifiHwReadParameterUlong(
                         APPLE_BCM_WIFI_REG_BACKPLANE_ROUTE, 1u) != 0u;
    Context->StartTelemetry.tcm_backplane_enabled = backplaneRoute ? 1u : 0u;
    Context->StartTelemetry.tcm_probe_refuted = 1u;

    bounds.bar2_length = (uint32_t)Context->Bar2Length;
    bounds.ram_base = hw->RamBase;
    bounds.ram_size = hw->RamSize;
    bounds.window_proven = hw->TcmWindowProven ? 1 : 0;
    backend = AppleBcmWifiSelectTcmBackend(&bounds, backplaneRoute);

    /* Taken once, here, before any gate can return: a boot that REFUSES is
     * the case this sample exists for, so every exit from this function must
     * carry it. */
    AppleBcmWifiHwSamplePowerDomain(Context,
                                    APPLE_BCM_WIFI_POWER_SLOT_PREDOWNLOAD);

    /*
     * The edge is the precondition for BOTH routes. The +0x11084 abort
     * family that got the backplane route disabled was a cold-chip artifact,
     * and "cold" on this part means "before the sys_mem reset->up edge".
     */
    if (Context->StartTelemetry.d0_sys_mem_edge_performed == 0u &&
        Context->StartTelemetry.tcm_reedge_performed == 0u) {
        Context->StartTelemetry.download_reached =
            APPLE_BCM_WIFI_DOWNLOAD_REFUSED_UNARMED;
        Context->StartTelemetry.tcm_gate =
            (uint32_t)APPLE_BCM_WIFI_TCM_GATE_DIRECT_NOT_ARMED;
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_TCM_DECODE_UNPROVEN;
        AppleBcmWifiHwPublishTelemetryAtSite(
            Context, APPLE_BCM_WIFI_PUBLISH_SITE_TCM_APERTURE_PROBE, TRUE);
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "refusing every TCM route: the sys_mem reset->up edge did not "
               "complete this boot, and on this part 'cold' means exactly "
               "that\n");
        return STATUS_DEVICE_NOT_READY;
    }

    if (backend == APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
        hw->TcmBackend = (ULONG)backend;
        Context->StartTelemetry.tcm_backend = (uint32_t)hw->TcmBackend;
        /* SELECTED, not proven (renamed 0.66.0.0, value 13 unchanged): the
         * only thing established here is arithmetic route selection. What is
         * PROVEN about the backplane route is established later, by the
         * two-ended gate, and lives in tcm_backplane_gate_state. */
        Context->StartTelemetry.tcm_gate =
            (uint32_t)APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_SELECTED;
        Context->StartTelemetry.firmware_signed_step = 0u;
        HW_LOG(DPFLTR_INFO_LEVEL,
               "TCM route: BAR0 4-KiB backplane window over RAM "
               "[0x%08lx,0x%08lx), backplane base 0x%08lx. No BAR2 "
               "transaction will be issued\n",
               hw->RamBase, hw->RamBase + hw->RamSize,
               (ULONG)hw->TcmBackplaneBase);
        return STATUS_SUCCESS;
    }

    if (backend != APPLE_BCM_WIFI_TCM_BACKEND_BAR2) {
        Context->StartTelemetry.tcm_gate =
            (uint32_t)APPLE_BCM_WIFI_TCM_GATE_OUTSIDE_GRANT;
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_TCM_DECODE_UNPROVEN;
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "native TCM route refused: derived RAM [0x%08lx,0x%08lx) "
               "does not fit the translated 0x%lx-byte BAR2 grant\n",
               hw->RamBase, hw->RamBase + hw->RamSize, Context->Bar2Length);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * ==================================================================
     * THE ARMING GATE (0.40.0.0). READ THE COMMENT ON
     * APPLE_BCM_WIFI_REG_TCM_DIRECT_ARMED BEFORE CHANGING THIS.
     * ==================================================================
     *
     * What used to be here was an unconditional assignment of TRUE to
     * hw->TcmDecodeProven, justified in its own comment as "resource 2 is
     * the flat TCM aperture, native brcmfmac contract"
     * -- an assertion from arithmetic and upstream precedent, with no
     * measurement behind it, that re-opened the total BAR2 gate. MEASURED
     * 2026-08-06: with it in place the guest takes an external abort inside
     * HwRead32() and hangs at the hypervisor before SSH is reachable, on
     * every boot. That is not a failed experiment, it is an experiment that
     * destroys its own instrumentation.
     *
     * Sample the power domain and FLUSH first, so the record survives
     * whichever way the gate goes -- and, when the gate refuses, so a boot
     * that costs nothing still returns the measurement this version exists
     * to take.
     */
    /*
     * 0.41.0.0: the precondition is a MEASURED EDGE, not a knob and not
     * upstream precedent. AppleBcmWifiHwRearmSysMemDecoderForD0() only sets
     * d0_sys_mem_edge_performed after it has read RESET_CTL back asserted
     * and then read it back deasserted, both through BAR0. Without that,
     * BAR2 has never been observed to decode on this part and nothing may
     * touch it.
     *
     * TcmDirectArmed survives as an explicit OPT-OUT (set it to 0) for boots
     * whose purpose is machine stability rather than radio bring-up. Its
     * default is now 1, because the edge is measured rather than assumed.
     */
    if (AppleBcmWifiHwReadParameterUlong(
            APPLE_BCM_WIFI_REG_TCM_DIRECT_ARMED, 1u) == 0u) {
        Context->StartTelemetry.download_reached =
            APPLE_BCM_WIFI_DOWNLOAD_REFUSED_UNARMED;
        Context->StartTelemetry.tcm_gate =
            (uint32_t)APPLE_BCM_WIFI_TCM_GATE_DIRECT_NOT_ARMED;
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_TCM_DECODE_UNPROVEN;
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_DECODE_UNPROVEN);
        AppleBcmWifiHwPublishTelemetryAtSite(
            Context, APPLE_BCM_WIFI_PUBLISH_SITE_TCM_APERTURE_PROBE, TRUE);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "REFUSING the direct BAR2 TCM route for RAM [0x%08lx,0x%08lx) "
               "inside a 0x%lx-byte grant: the arithmetic fits, and NOTHING "
               "has shown the endpoint decodes the address. Every previous "
               "attempt ended in an external abort at BAR2 + 0x%08lx that "
               "took the guest down before it could be inspected. Telemetry "
               "has been flushed and includes the PCIe2 clock/power-domain "
               "sample. To reproduce the abort deliberately, set "
               "Services\\AppleBcmWifi\\Parameters\\TcmDirectArmed = 1 and "
               "expect the machine to die\n",
               hw->RamBase, hw->RamBase + hw->RamSize, Context->Bar2Length,
               hw->RamBase);
        return STATUS_DEVICE_NOT_READY;
    }

    HW_LOG(DPFLTR_WARNING_LEVEL, "%s",
           "TcmDirectArmed is set: taking the direct BAR2 route. If this "
           "part still does not decode RamBase, the next BAR2 read is an "
           "external abort and the guest stops here\n");
    hw->TcmDecodeProven = TRUE;
    hw->TcmBackend = (ULONG)backend;
    Context->StartTelemetry.tcm_backend = (uint32_t)hw->TcmBackend;
    Context->StartTelemetry.tcm_gate =
        (uint32_t)APPLE_BCM_WIFI_TCM_GATE_DECODE_PROVEN;
    Context->StartTelemetry.tcm_decode_proven = 1u;
    Context->StartTelemetry.firmware_signed_step = 0u;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "native TCM route selected: direct BAR2, RAM [0x%08lx,0x%08lx), "
           "grant 0x%lx; legacy BAR0 route/probe knobs are ignored\n",
           hw->RamBase, hw->RamBase + hw->RamSize, Context->Bar2Length);
    return STATUS_SUCCESS;
}

/*
 * Snapshot the Broadcom vendor config windows while the device is provably
 * healthy, and restore them if the signed release loses them.
 *
 * WHY A SNAPSHOT AND NOT A CONSTANT. The correct value of config 0x84 for the
 * Wi-Fi function is whatever made THIS boot's firmware download work -- the
 * whole 2.2 MB image went through BAR2 with these values a moment earlier, so
 * they are measured-good by construction. hci_bcm4377.c's BCM4388 default
 * (0x19000000, ported at AppleBcmBluetoothCore.c:318) is for the BLUETOOTH
 * function; reusing it here would be exactly the kind of same-family constant
 * this driver refuses to invent. If the snapshot and that default happen to
 * agree, that is corroboration -- both are recorded.
 */
static VOID
AppleBcmWifiHwSnapshotVendorWindows(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG value = 0;

    /* The whole vendor set, recorded whenever this runs, so "was 0x84 ever
     * non-zero on fn0?" is answerable from any record rather than only from
     * the one taken before the release. */
    if (NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_BAR0_WINDOW2, &value)))
        Context->StartTelemetry.firmware_cfg_bar0_window2 = (uint32_t)value;
    if (NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_BAR0_CORE2_WINDOW1, &value)))
        Context->StartTelemetry.firmware_cfg_core2_window1 = (uint32_t)value;
    if (NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_BAR0_CORE2_WINDOW2, &value)))
        Context->StartTelemetry.firmware_cfg_core2_window2 = (uint32_t)value;
    if (NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_SUBSYSTEM_CONTROL, &value)))
        Context->StartTelemetry.firmware_cfg_subsystem_control =
            (uint32_t)value;

    hw->VendorWindowsValid = FALSE;
    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_BAR2_WINDOW, &hw->Bar2Window)) ||
        !NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_BAR0_WINDOW1, &hw->Bar0Window1)))
        return;
    if (hw->Bar2Window == 0xffffffffu)
        return;
    hw->VendorWindowsValid = TRUE;
    Context->StartTelemetry.firmware_bar2_window_before = hw->Bar2Window;
    Context->StartTelemetry.firmware_bar0_window1_before = hw->Bar0Window1;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "vendor config windows before the CA7 release: BAR2_WINDOW "
           "(0x84) = 0x%08lx, BAR0_WINDOW1 (0x80) = 0x%08lx\n",
           hw->Bar2Window, hw->Bar0Window1);
}


/*
 * Turn the failure into the experiment: when TCM is unreachable, read what IS
 * reachable -- the ARM core's wrapper and ChipCommon, through BAR0, which
 * every measurement so far shows stays alive.
 *
 * This answers the question the vstatus word cannot, because vstatus lives in
 * the aperture that closed: IS THE CA7 ACTUALLY RUNNING? RESET_CTL bit 0 set
 * means it is back in (or never left) reset -- i.e. the ROM rejected the
 * image or never started it. Clear, with IOCTL's CPUHALT clear, means it is
 * executing and the silence is the firmware's, not the ROM's.
 *
 * m1n1's hardware-observed 4388 map puts the CA7 wrapper at 0x18120000
 * (trace_wlan.py:463, "arm_ca7"); the driver uses the EROM-enumerated address
 * rather than that constant, and records both so a disagreement is visible.
 */
static VOID
AppleBcmWifiHwCaptureBackplaneDiagnostics(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ULONG chipId = 0xffffffffu;
    ULONG watchdog = 0xffffffffu;
    ULONG mailbox;

    /*
     * REWRITTEN 0.21.0.0, AND THE REASON IS THE POINT.
     *
     * This function used to read the ARM CA7 wrapper's AI_IOCTL and
     * AI_RESET_CTL through AppleBcmWifiBackplaneRead32(), i.e. through the
     * DYNAMIC BAR0 window -- and that is what bugchecked 0.20.0.0:
     *
     *     ESR 0x92000010  DFSC 0x10 (synchronous external abort)
     *     FAR 0x5c20f0408   == BAR0 + 0x408 == AI_IOCTL through the window
     *
     * The windowed page had ALREADY been measured dead in exactly this state
     * and reported; the diagnostic was written anyway. It was a diagnostic
     * that crashed the machine while trying to explain a crash, and it
     * preempted the telemetry the whole build existed to publish.
     *
     * THAT WAS THE PRE-EDGE STATE, AND IT NO LONGER APPLIES (0.45.0.0).
     * MEASURED 2026-08-06 in m1n1, the CA7 wrapper at 0x18120000 answers
     * from cold: IOCTL 0x00000000, RESET_CTL 0x00000001. The 0.20.0.0
     * bugcheck was the dead-BAR0 window, not this register.
     *
     * AppleBcmWifiHwCaptureArmCoreState() now fills firmware_arm_ioctl_post
     * and firmware_arm_reset_ctl_post with a real reading taken either side
     * of the release, gated on the edge and cross-checked against the fixed
     * PCIe2 alias so a window that failed to move cannot fake it. The
     * 0xffffffff sentinel is retired -- it had stood in for a measurement
     * for twenty-five versions and reads exactly like a dead aperture.
     */
    if (AppleBcmWifiHwFixedChipCommonRead32(Context, APPLE_BCM_WIFI_CC_CHIPID,
                                            &chipId))
        Context->StartTelemetry.firmware_backplane_probe = (uint32_t)chipId;
    if (AppleBcmWifiHwFixedChipCommonRead32(
            Context, APPLE_BCM_WIFI_CC_WATCHDOG, &watchdog))
        Context->StartTelemetry.firmware_chipcommon_watchdog =
            (uint32_t)watchdog;
    mailbox = AppleBcmWifiHwProbeMailbox(Context);

    /*
     * 0.45.0.0: no longer stamped with the 0xffffffff "not attempted"
     * sentinel here. AppleBcmWifiHwCaptureArmCoreState() fills both fields
     * with a real reading taken either side of the release, and a capture
     * that was refused says so in arm_state_valid rather than by looking
     * like a dead aperture.
     */

    HW_LOG(DPFLTR_ERROR_LEVEL,
           "post-failure backplane state, FIXED apertures only: ChipCommon "
           "chipid 0x%08lx, watchdog 0x%08lx, PCIe2 MAILBOXINT 0x%08lx. The "
           "ARM core's wrapper is reachable only through the dynamic BAR0 "
           "window, which is measured dead in this state, so it is "
           "deliberately NOT read -- that read bugchecked 0.20.0.0\n",
           chipId, watchdog, mailbox);
}

/*
 * Clear PCI Status' latched error bits (they are write-1-to-clear) so that
 * finding Signaled Target Abort set AFTER the CA7 release is evidence about
 * this boot rather than about anything that happened during bring-up.
 */
static VOID
AppleBcmWifiHwClearLatchedPciErrors(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ULONG commandStatus = 0;

    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &commandStatus)) ||
        commandStatus == 0xffffffffu)
        return;
    if (((commandStatus >> 16) & APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK) == 0)
        return;
    (VOID)AppleBcmWifiConfigWrite32(
        Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, commandStatus);
}

/*
 * Write a PCI config dword indirectly through the PCIe2 core's CONFIGADDR /
 * CONFIGDATA registers via the config-0x80 windowed PCIe2 core (NOT the fixed
 * BAR0 + 0x2000 alias, which does not execute config-register side effects on
 * BCM4388 silicon). Falls back to Pcie2Write32 only when the windowed path is
 * unavailable.
 */
static BOOLEAN
AppleBcmWifiPcie2IndirectConfigWrite32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                       ULONG CfgOffset, ULONG Value)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG pageOffset = 0;

    if (hw->Pcie2.base_address != 0u && !hw->Pcie2WindowLatched &&
        KeGetCurrentIrql() == PASSIVE_LEVEL &&
        NT_SUCCESS(AppleBcmWifiSelectBackplaneWindow(
            Context, hw->Pcie2.base_address, &pageOffset)) &&
        pageOffset == 0u &&
        Context->Bar0Length >= APPLE_BCM_WIFI_PCIE2_CONFIGDATA + sizeof(ULONG)) {
        HwWrite32(Context, Context->Bar0,
                  pageOffset + APPLE_BCM_WIFI_PCIE2_CONFIGADDR, CfgOffset);
        HwWrite32(Context, Context->Bar0,
                  pageOffset + APPLE_BCM_WIFI_PCIE2_CONFIGDATA, Value);
        KeMemoryBarrier();
        return TRUE;
    }

    if (hw->FixedPcie2Verified &&
        Pcie2Write32(Context, APPLE_BCM_WIFI_PCIE2_CONFIGADDR, CfgOffset) &&
        Pcie2Write32(Context, APPLE_BCM_WIFI_PCIE2_CONFIGDATA, Value)) {
        KeMemoryBarrier();
        return TRUE;
    }

    return FALSE;
}

/*
 * Clear sticky PMCSR.PME_Status (bit 15, RW1C) and PME_En (bit 8) plus S4-
 * restored ASPM / L1SS enables when in D0 so a prior D3/S4 or failed restart
 * cannot carry PME_Status=1 or L1/L1SS power management into firmware boot
 * (which causes BCM4388 dual-function Error Attention / TRAP 4 on idle dvfs).
 */
static VOID
AppleBcmWifiHwClearPmeStatus(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ULONG pmCap = 0;
    ULONG pcieCap = 0;
    ULONG pmcsr = 0xffffffffu;
    ULONG pmcsrAfter = 0xffffffffu;
    ULONG cleared;

    if (NT_SUCCESS(AppleBcmWifiHwFindPciCapability(
            Context, APPLE_BCM_WIFI_PCI_CAP_ID_POWER_MANAGEMENT, &pmCap)) &&
        NT_SUCCESS(AppleBcmWifiConfigRead32(Context, pmCap + 4u, &pmcsr)) &&
        pmcsr != 0xffffffffu &&
        (pmcsr & APPLE_BCM_WIFI_PCI_PMCSR_STATE_MASK) == 0u &&
        (pmcsr & 0x8100u) != 0u) {
        cleared = (pmcsr & ~0x0103u) | 0x8000u;
        (VOID)AppleBcmWifiConfigWrite32(Context, pmCap + 4u, cleared);
        (VOID)AppleBcmWifiConfigRead32(Context, pmCap + 4u, &pmcsrAfter);
        if ((pmcsrAfter & 0x8100u) != 0u) {
            /* pci.sys filters SetBusData writes to PMCSR; clear via windowed
             * PCIe2 CONFIGADDR/CONFIGDATA, first with RW1C bit 15 = 1, then
             * direct bit 15 = 0 if internal DBI shadow treats it as RW. */
            if (AppleBcmWifiPcie2IndirectConfigWrite32(Context, pmCap + 4u,
                                                       cleared)) {
                (VOID)AppleBcmWifiConfigRead32(Context, pmCap + 4u,
                                               &pmcsrAfter);
            }
            if ((pmcsrAfter & 0x8100u) != 0u &&
                AppleBcmWifiPcie2IndirectConfigWrite32(
                    Context, pmCap + 4u, pmcsr & ~0x8103u)) {
                (VOID)AppleBcmWifiConfigRead32(Context, pmCap + 4u,
                                               &pmcsrAfter);
            }
        }
        HW_LOG(DPFLTR_INFO_LEVEL,
               "cleared sticky PMCSR PME bits: 0x%08lx -> 0x%08lx\n",
               pmcsr, pmcsrAfter);
    }

    /* Disable ASPM (Link Control bits [1:0]) if pci.sys restored it on S4. */
    if (NT_SUCCESS(AppleBcmWifiHwFindPciCapability(
            Context, APPLE_BCM_WIFI_PCI_CAP_ID_EXPRESS, &pcieCap))) {
        ULONG linkCtrl = 0xffffffffu;
        ULONG linkOff = pcieCap + APPLE_BCM_WIFI_PCIE_CAP_LINK_CONTROL_STATUS;

        if (NT_SUCCESS(AppleBcmWifiConfigRead32(Context, linkOff, &linkCtrl)) &&
            linkCtrl != 0xffffffffu &&
            (linkCtrl & APPLE_BCM_WIFI_LINK_CTRL_ASPM_MASK) != 0u) {
            ULONG newLink = linkCtrl & ~APPLE_BCM_WIFI_LINK_CTRL_ASPM_MASK;
            ULONG linkAfter = 0xffffffffu;

            (VOID)AppleBcmWifiConfigWrite32(Context, linkOff, newLink);
            (VOID)AppleBcmWifiConfigRead32(Context, linkOff, &linkAfter);
            if ((linkAfter & APPLE_BCM_WIFI_LINK_CTRL_ASPM_MASK) != 0u) {
                (VOID)AppleBcmWifiPcie2IndirectConfigWrite32(Context, linkOff,
                                                             newLink);
                (VOID)AppleBcmWifiConfigRead32(Context, linkOff, &linkAfter);
            }
            HW_LOG(DPFLTR_INFO_LEVEL,
                   "cleared PCIe Link Control ASPM: 0x%08lx -> 0x%08lx\n",
                   linkCtrl, linkAfter);
        }
    }

    /* Disable L1 Substates (Ext Cap 0x001E, CTL1 bits [3:0]) if restored. */
    {
        ULONG extOff = 0x100u;
        ULONG steps;

        for (steps = 0; steps < APPLE_BCM_WIFI_PCI_CAP_WALK_MAX &&
                        extOff >= 0x100u && extOff <= 0xffcu &&
                        (extOff & 3u) == 0u;
             steps++) {
            ULONG hdr = 0xffffffffu;
            ULONG capId;
            ULONG nextOff;

            if (!NT_SUCCESS(AppleBcmWifiConfigRead32(Context, extOff, &hdr)) ||
                hdr == 0u || hdr == 0xffffffffu)
                break;
            capId = hdr & 0xffffu;
            nextOff = (hdr >> 20) & 0xffcu;
            if (capId == 0x001eu) {
                ULONG ctl1 = 0xffffffffu;
                ULONG ctl1Off = extOff + 0x08u;

                if (NT_SUCCESS(AppleBcmWifiConfigRead32(Context, ctl1Off,
                                                        &ctl1)) &&
                    ctl1 != 0xffffffffu && (ctl1 & 0x0fu) != 0u) {
                    ULONG newCtl1 = ctl1 & ~0x0fu;
                    ULONG ctl1After = 0xffffffffu;

                    (VOID)AppleBcmWifiConfigWrite32(Context, ctl1Off, newCtl1);
                    (VOID)AppleBcmWifiConfigRead32(Context, ctl1Off,
                                                   &ctl1After);
                    if ((ctl1After & 0x0fu) != 0u) {
                        (VOID)AppleBcmWifiPcie2IndirectConfigWrite32(
                            Context, ctl1Off, newCtl1);
                        (VOID)AppleBcmWifiConfigRead32(Context, ctl1Off,
                                                       &ctl1After);
                    }
                    HW_LOG(DPFLTR_INFO_LEVEL,
                           "cleared PCIe L1SS CTL1 @0x%lx: 0x%08lx -> 0x%08lx\n",
                           ctl1Off, ctl1, ctl1After);
                }
                break;
            }
            if (nextOff == 0u || nextOff == extOff)
                break;
            extOff = nextOff;
        }
    }
}

/*
 * Read the signed bootloader's verification area straight back out of TCM.
 *
 * The host placed 0x28 zero bytes there as the BRCMF_VSTATUS_MAGIC rTLV
 * (pcie.c:1990-1993 and :2008); upstream never reads it back, and this driver
 * does, because the whole cost of the 2026-08-01 diagnosis was that the only
 * evidence available was one NTSTATUS. Anything non-zero here was written by
 * the bootloader after the CA7 was released, so:
 *
 *   - all zero, firmware not up  -> the bootloader did not get as far as
 *                                   recording a verdict (bad trailer layout,
 *                                   or entry never happened);
 *   - non-zero, firmware not up  -> the bootloader ran and REJECTED the
 *                                   image, and these words say why;
 *   - non-zero, firmware up      -> normal; recorded anyway so a working
 *                                   value is on file to compare against.
 *
 * Never fails the caller: this is evidence collection on a path that has
 * already decided what it is going to return.
 */
static VOID
AppleBcmWifiReadVerificationStatus(
    PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
    const struct apple_bcm_wifi_footer_layout *Layout)
{
    UCHAR raw[APPLE_BCM_WIFI_VSTATUS_SIZE];
    ULONG index;

    if (Layout->vstatus_address == 0 || Layout->vstatus_length == 0)
        return;
    if (!TcmCopyOut(Context, Layout->vstatus_address, raw, sizeof(raw))) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "cannot read the firmware verification area back from "
               "TCM+0x%08lx\n",
               (ULONG)Layout->vstatus_address);
        return;
    }
    for (index = 0;
         index < sizeof(Context->StartTelemetry.firmware_vstatus) / 4u;
         index++) {
        Context->StartTelemetry.firmware_vstatus[index] =
            (uint32_t)raw[index * 4u] |
            ((uint32_t)raw[index * 4u + 1u] << 8) |
            ((uint32_t)raw[index * 4u + 2u] << 16) |
            ((uint32_t)raw[index * 4u + 3u] << 24);
    }
    /* Stamped HERE, after the bytes are in the record, and nowhere else
     * (0.67.0.0). Until now the caller set this bit unconditionally after
     * the call returned, so both early-returns above -- no layout, refused
     * copy -- produced a record claiming a read that never landed. The gen
     * 172 analysis survived that only because the post-release sampler's
     * slot list independently corroborated the read; the bit now means what
     * it says on its own. */
    Context->StartTelemetry.post_release_sampled |=
        APPLE_BCM_WIFI_POST_RELEASE_VSTATUS_READ;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "firmware verification area at TCM+0x%08lx: %08lx %08lx %08lx "
           "%08lx %08lx %08lx %08lx %08lx %08lx %08lx\n",
           (ULONG)Layout->vstatus_address,
           (ULONG)Context->StartTelemetry.firmware_vstatus[0],
           (ULONG)Context->StartTelemetry.firmware_vstatus[1],
           (ULONG)Context->StartTelemetry.firmware_vstatus[2],
           (ULONG)Context->StartTelemetry.firmware_vstatus[3],
           (ULONG)Context->StartTelemetry.firmware_vstatus[4],
           (ULONG)Context->StartTelemetry.firmware_vstatus[5],
           (ULONG)Context->StartTelemetry.firmware_vstatus[6],
           (ULONG)Context->StartTelemetry.firmware_vstatus[7],
           (ULONG)Context->StartTelemetry.firmware_vstatus[8],
           (ULONG)Context->StartTelemetry.firmware_vstatus[9]);
}

/* ==========================================================================
 * Stage 3: firmware download
 * ========================================================================== */

/* brcmf_pcie_enter_download_state(), including the Apple PCIe2 TLCNTRL_5
 * write. The fixed PCIe2 aperture is verified first so boot-time MSI service
 * never depends on whichever core config 0x80 currently selects. */
static NTSTATUS
AppleBcmWifiHwEnterDownloadState(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    NTSTATUS status;

    status = AppleBcmWifiHwVerifyFixedPcie2Aperture(Context);
    if (!NT_SUCCESS(status))
        return status;
    AppleBcmWifiHwClearPmeStatus(Context);
    status = AppleBcmWifiHwSizeNativeTcmAperture(Context);
    if (!NT_SUCCESS(status))
        return status;
    if (!Pcie2Write32(Context, hw->Reg.MailboxMask, 0u) ||
        !Pcie2Write32(Context, hw->Reg.MailboxInt, 0xffffffffu))
        return STATUS_DEVICE_NOT_READY;

    status = AppleBcmWifiConfigWrite32(Context, APPLE_BCM_WIFI_PCI_CFG_INTMASK,
                                       0u);
    if (!NT_SUCCESS(status))
        return status;
    if ((Context->ChipCommonId & 0xffffu) != APPLE_BCM_WIFI_CHIP_ID_4378) {
        if (!AppleBcmWifiPcie2IndirectConfigWrite32(
                Context, APPLE_BCM_WIFI_PCIE2_CFGREG_TLCNTRL_5, 0xffffffffu))
            return STATUS_DEVICE_NOT_READY;
    }

    KeMemoryBarrier();
    HW_LOG(DPFLTR_INFO_LEVEL, "%s",
           "entered native firmware-download state: TCM aperture sized, "
           "mailbox masked/cleared, PCI interrupt mask cleared, TLCNTRL_5 "
           "acknowledged through the verified fixed PCIe2 aperture\n");
    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmWifiHwDownloadFirmware(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               const UCHAR *Firmware, ULONG FirmwareLength,
                               const UCHAR *Nvram, ULONG NvramLength,
                               const UCHAR *Signature, ULONG SignatureLength)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG sharedAddressWordOffset;
    ULONG resetVector;
    ULONG sharedAddress = 0;
    ULONG sharedAddressWritten = 0;
    ULONG64 waitStart100ns = 0;
    ULONG attempt;
    ULONG attempts;
    NTSTATUS status;
    PUCHAR strippedNvram = NULL;
    /* uint32_t, not ULONG: the Core/SignedBoot layer is plain C and takes
     * uint32_t* -- which is `unsigned int` where ULONG is `unsigned long`,
     * the same width but a different type to the compiler. */
    uint32_t strippedNvramLength = 0;
    PUCHAR trailer = NULL;
    SIZE_T trailerCapacity = 0;
    UCHAR seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    struct apple_bcm_wifi_footer_layout layout;
    uint32_t liveness = (uint32_t)APPLE_BCM_WIFI_LIVENESS_UNKNOWN;
    BOOLEAN livenessLost = FALSE;
    LONG bootInterruptsBefore = 0;

    RtlZeroMemory(&layout, sizeof(layout));
    RtlZeroMemory(seed, sizeof(seed));

    if (Firmware == NULL || FirmwareLength == 0)
        return STATUS_INVALID_PARAMETER;

    /* Rung 1 of the download-entry ladder (0.66.0.0): the work item called
     * into this function. Every rung from here to COPY_RETURNED is a plain
     * publish; only the two pre-read-back rungs inside the gate flush. */
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_ENTERED, FALSE);

    /*
     * THE SIGNATURE GATE. Deliberately here, before a single byte is written,
     * and deliberately NOT a silent fall-through to an unsigned boot -- see
     * AppleBcmWifiChipRequiresSignedFirmware() in AppleBcmWifiSignedBoot.h.
     * The 2026-08-01 boot failed in a way that was indistinguishable from a
     * dead image precisely because nothing anywhere said "the signature step
     * did not run".
     */
    if (AppleBcmWifiChipRequiresSignedFirmware(Context->ChipCommonId) &&
        (Signature == NULL || SignatureLength == 0)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "chip 0x%04lx boots SIGNED firmware and no signature blob was "
               "staged. brcmfmac would silently boot unsigned here "
               "(pcie.c:2036-2040, the .sig request is REQF_OPTIONAL at "
               "pcie.c:2619-2620); this driver refuses, because an unsigned "
               "boot on this part presents as \"image copied, CA7 released, "
               "nothing ever published\" with no other symptom. Add the "
               "wifi_signature role to the manifest\n",
               Context->ChipCommonId & 0xffffu);
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_SIGNATURE_REQUIRED;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    /*
     * No TCM access at all until the window is proven. Stated here as well as
     * in the choke point because this is the function that would otherwise
     * write a megabyte of firmware into an aperture nobody has established
     * the silicon backs -- and the writes are POSTED, so they would not even
     * announce themselves. That is exactly how 2026-07-31 played out: the
     * copy and both preparatory writes went out silently, and the FIRST READ
     * turned the accumulated mistake into a frozen guest.
     */
    if (!hw->TcmWindowProven) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "refusing to download firmware: the RAM window has not been "
               "derived from the memory core and proven\n");
        AppleBcmWifiSetBackplaneDetail(
            Context, APPLE_BCM_WIFI_BACKPLANE_TCM_WINDOW_UNPROVEN);
        /* Record what IS known even here, so a record that stops this early
         * still carries the granted length and config 0x84 rather than
         * leaving the whole v14 block zero. */
        Context->StartTelemetry.tcm_granted_length =
            (uint32_t)Context->Bar2Length;
        Context->StartTelemetry.tcm_window_base = hw->RamBase;
        Context->StartTelemetry.tcm_window_length = hw->RamSize;
        Context->StartTelemetry.tcm_gate =
            (uint32_t)APPLE_BCM_WIFI_TCM_GATE_WINDOW_UNPROVEN;
        return STATUS_DEVICE_NOT_READY;
    }

    /*
     * The image may carry its own RAM size, and when it does it WINS --
     * brcmf_pcie_adjust_ramsize() (pcie.c:1755-1770), called from
     * brcmf_pcie_setup() at pcie.c:2537 before the download.
     *
     * Mainline assigns it unconditionally. Here it is re-validated first,
     * because an over-large ramsize is not a failed download on this platform
     * -- the very next thing that happens is a write at rambase+ramsize-4.
     */
    {
        uint32_t imageRamSize = hw->RamSize;

        if (AppleBcmWifiAdjustRamSize(Firmware, FirmwareLength,
                                      &imageRamSize)) {
            HW_LOG(DPFLTR_INFO_LEVEL,
                   "the firmware image carries a ramsize record ('SMAR' at "
                   "+0x%x): 0x%lx bytes, against 0x%lx derived from the "
                   "sys_mem core\n",
                   APPLE_BCM_WIFI_RAMSIZE_OFFSET, imageRamSize,
                   hw->RamSizeDerived);
            if (imageRamSize == 0 ||
                imageRamSize > APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE ||
                Context->Bar2Length < hw->RamBase ||
                Context->Bar2Length - hw->RamBase < imageRamSize) {
                HW_LOG(DPFLTR_ERROR_LEVEL,
                       "the image's RAM window [0x%08lx,+0x%08lx) does not fit "
                       "in the 0x%lx-byte BAR2. brcmfmac would take this size "
                       "unconditionally; refusing instead, because the next "
                       "access would be outside the aperture\n",
                       hw->RamBase, imageRamSize, Context->Bar2Length);
                AppleBcmWifiSetBackplaneDetail(
                    Context,
                    APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMAGE_TOO_BIG);
                return STATUS_INVALID_IMAGE_FORMAT;
            }
            hw->RamSize = imageRamSize;
        }
    }

    if (FirmwareLength > hw->RamSize) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "firmware is 0x%lx bytes but the RAM window is only 0x%lx\n",
               FirmwareLength, hw->RamSize);
        return STATUS_INVALID_IMAGE_FORMAT;
    }
    if (NvramLength > hw->RamSize - FirmwareLength) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "firmware (0x%lx) + NVRAM (0x%lx) exceed the 0x%lx RAM window\n",
               FirmwareLength, NvramLength, hw->RamSize);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    Context->StartTelemetry.firmware_image_length = FirmwareLength;
    Context->StartTelemetry.nvram_source_length = NvramLength;
    Context->StartTelemetry.firmware_signature_length = SignatureLength;

    /*
     * ==================================================================
     * THE DAY-ONE CHECK THAT WAS NEVER THERE.
     * ==================================================================
     *
     * MEASURED 2026-08-01, at the hold, on the live part:
     *
     *   WiFi fn0:  0x70=18101000 0x74=00000000 0x78=00000000
     *              0x80=18123000 0x84=00000000 0x88=00080380
     *   BT   fn1:  0x80=18002000 0x84=19000000
     *
     * fn0's BAR2_WINDOW is ZERO, and with it zero the BAR2 aperture decodes
     * NOTHING -- every offset target-aborts, including offset 0. Writing
     * 0x19000000 (Bluetooth's value) to fn0's 0x84 revived it on the spot.
     *
     * WHY THAT IS CATASTROPHIC AND WAS INVISIBLE. PCIe writes are POSTED. A
     * 2 270 871-byte image pushed into an aperture that decodes nothing
     * produces no error at all -- the writes are swallowed, the copy
     * "succeeds", the CA7 is released into empty space, the firmware never
     * runs, the mailbox never signals, and the only thing that ever
     * complained was a READ. Every symptom of the last several boots is
     * consistent with the image never having landed.
     *
     * WHY NOTHING CAUGHT IT. AppleBcmWifi.c:860-872 deliberately declined to
     * write 0x84 on fn0, reasoning that doing so "would repoint the BAR2/TCM
     * aperture the firmware download depends on". That assumed something else
     * had programmed it. Nothing had: m1n1 does not, Windows' PCI driver does
     * not (these are vendor registers), and AppleBcmBluetooth programs only
     * fn1's. The assumption was never checked, and checking it costs one
     * config read.
     *
     * WHAT THIS DOES NOT DO. It does not invent a value. The correct 0x84 for
     * fn0 is not yet established -- setting it to 0x19000000 makes BAR2
     * decode only [0, 0x200000), which STOPS exactly at RamBase, and a second
     * probe at 0x19200000 left offset 0 unchanged, so the encoding is not a
     * plain base and the aperture geometry is still an open question. Copying
     * Bluetooth's constant into the Wi-Fi function on that evidence is
     * precisely the kind of same-family guess this driver refuses. So: refuse,
     * name it, record the whole window set, and let the measurement decide.
     */
    /*
     * ==================================================================
     * ORDER: SIZE FIRST, RECORD SECOND, PROVE THIRD.
     * ==================================================================
     *
     * CORRECTED 0.20.0.0, and the correction matters more than the code.
     *
     * 0.19.0.0 refused the download whenever config 0x84 (BAR2_WINDOW) read
     * zero, and that refusal ran BEFORE the aperture sizing quirk -- so the
     * quirk became unreachable, and the live 0.19.0.0 record shows exactly
     * that: signed_step 22 (BAR2_WINDOW_UNSET) with every v9/v10/v11 field
     * still zero, because the driver bailed before any of them ran.
     *
     * That gate was MY INFERENCE, taken from AppleBcmBluetooth writing 0x84
     * for fn1, and upstream contradicts it: brcmfmac NEVER writes config
     * 0x84. The only config writes in the whole of pcie.c are BAR0_WINDOW
     * (0x80, pcie.c:716/721/2198), LINK_STATUS_CTRL (:760/:792), INTMASK
     * (:849) and SBMBX (:915/:920). brcmfmac runs BCM4388 on this exact
     * silicon under Asahi Linux without ever programming 0x84 -- but it does
     * run brcmf_pcie_attach()'s sizing quirk at every probe (pcie.c:2513).
     *
     * So "0x84 must be non-zero" is an unverified precondition of my own
     * invention that was blocking the one upstream-cited step which might
     * establish it. It is demoted to advisory here.
     *
     * The REAL gate is the posted-write probe below: it asks the only
     * question that matters -- does the aperture actually decode
     * [RamBase, RamBase + RamSize)? -- it is evidence rather than inference,
     * it is correct under every hypothesis about which register does what,
     * and it costs nothing because writes cannot fault.
     *
     * The 0.19.0.0 boot also settled the history question outright: 0x84 was
     * zero on a fresh boot, long before any CA7 release, so nothing in the
     * chain has ever programmed it -- not m1n1, not Mu, not Windows' PCI
     * driver, and not us. It is the inherited power-on state.
     */
    /*
     * RECORD FIRST -- BEFORE ANY REGISTER IS TOUCHED, NOT MERELY BEFORE THE
     * DECISION. (Order changed 0.24.0.0.)
     *
     * Every value the BAR2 question needs is captured here: the length the
     * arbiter granted, config 0x84, the computed window, and the exact
     * address of the store that has never been safe to issue. It costs one
     * config-space read and no BAR2 transaction at all.
     *
     * It runs FIRST because the two calls below both write a register, and
     * this driver has already been burned once by a write whose damage
     * appeared somewhere other than where it was issued. If either of them
     * were to disturb the endpoint, the record is already stamped and the
     * boot still answers the question. There is no ordering in which
     * recording later is better.
     */
    AppleBcmWifiHwRecordTcmPlan(Context);
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_PLAN_RECORDED, FALSE);

    /*
     * The middle point of the bisection: after the framework's interrupt
     * connect (pci.sys has programmed the endpoint's MSI capability by now)
     * and before this function's own download preamble touches anything.
     * Combined with the AFTER_D0_EDGE and AFTER_REEDGE probes this brackets
     * both candidate intervals:
     *
     *   D0 ok, DOWNLOAD dead  -> the interrupt connect / power transition
     *   both ok, copy dead    -> the download preamble
     *   D0 dead               -> something inside D0Entry after the edge
     *   REEDGE ok, copy dead  -> the closure is in the handful of
     *                            instructions between them, and nothing in
     *                            that span touches the device
     */
    AppleBcmWifiHwProbeTcmRamBase(Context,
                                  APPLE_BCM_WIFI_TCM_PROBE_DOWNLOAD_ENTRY);
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_RAMBASE_PROBE_DONE, FALSE);

    /* Free, non-destructive, no BAR2 transaction: what the core itself says
     * about the aperture. Runs whatever the knobs are set to. The extended
     * -config copy runs immediately after the indirect one so the two can be
     * compared word for word; order matters only in that direction. */
    AppleBcmWifiHwReadBar2ConfigReadOnly(Context);
    AppleBcmWifiHwReadBarConfigBlockExt(Context);
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_CFG_SNAPSHOT_DONE, FALSE);

    status = AppleBcmWifiHwProbeTcmAperture(Context);
    if (!NT_SUCCESS(status))
        return status;
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_APERTURE_PROBED, FALSE);

    status = AppleBcmWifiHwEnterDownloadState(Context);
    if (!NT_SUCCESS(status)) {
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_TCM_DECODE_UNPROVEN;
        return status;
    }
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_STATE_ENTERED, FALSE);

    /*
     * The reset vector is the first little-endian word of the image:
     *   resetintr = get_unaligned_le32(fw->data);   (pcie.c:2066)
     * It is read from the caller's already-hash-verified buffer, before the
     * copy, so a partially-written TCM can never be the source of it.
     *
     * On the signed path it is computed and recorded but NOT written; see the
     * skip_reset_vector gate at the CA7 release below.
     */
    resetVector = (ULONG)Firmware[0] | ((ULONG)Firmware[1] << 8) |
                  ((ULONG)Firmware[2] << 16) | ((ULONG)Firmware[3] << 24);
    Context->StartTelemetry.firmware_reset_vector = resetVector;

    /*
     * ==================================================================
     * THE LAST SAFE MOMENT. SAMPLE, STAMP, FLUSH. (0.40.0.0)
     * ==================================================================
     *
     * Everything above this line is config space, PCIe2 registers and
     * arithmetic. The very next statement is the first BAR2 transaction of
     * the start, and on this platform that transaction has taken the machine
     * down ten times: an external abort at BAR2 + RamBase with nothing
     * written to the registry afterwards.
     *
     * MEASURED 2026-08-06: the surviving 0.38 record read stage 9 with
     * tcm_gate NOT_REACHED -- which looks exactly like "the download never
     * ran" and was in fact "the download ran and the machine died inside
     * it", because AppleBcmWifiHwRecordTcmPlan() stamps tcm_gate in MEMORY
     * and nothing between there and here publishes. That ambiguity cost a
     * full analysis cycle. It ends here.
     *
     * So: take the power-domain sample through the now-armed fixed alias
     * (the state the aperture is in at the instant it either works or does
     * not), stamp download_reached, and FLUSH. A hive write is cheap; a
     * hypervisor fault with no record is not.
     */
    /*
     * ==================================================================
     * ZERO GAP. THE EDGE RUNS AGAIN, HERE, AND NOTHING FOLLOWS IT BUT THE
     * COPY. (0.42.0.0)
     * ==================================================================
     *
     * MEASURED 2026-08-06, driver 0.41, generation 26: the D0Entry edge
     * completed and was verified, all 23 sys_mem banks read back over the
     * backplane, the TCM window was derived from them and decode was proven
     * -- and the first BAR2 access still aborted. The aperture is opened by
     * the edge and closed again before it is used.
     *
     * Between the two sit: the framework's interrupt connect (pci.sys
     * programming the endpoint's MSI capability), and this driver's own
     * download preamble. Every one of those was exonerated in isolation on
     * clean silicon; none was ever tested in sequence-context. Rather than
     * bisect that list one boot at a time, the edge is simply repeated at the
     * last instruction where it is still safe -- nothing is resident in TCM
     * yet, so a sys_mem reset costs nothing here.
     *
     * If the aperture is open after this and the copy succeeds, the killer
     * was in the gap and this closes it. If it still aborts, the killer is
     * NOT gap-resident and the next suspect is the D3->D0 transition or the
     * HV's emulation of BAR2 -- which is a much smaller search than the one
     * this replaces.
     *
     * The re-edge's receipts are kept separate from D0Entry's so the record
     * shows BOTH transitions rather than the second overwriting the first.
     */
    {
        uint32_t savedAsserted =
            Context->StartTelemetry.d0_sys_mem_reset_asserted;
        uint32_t savedPerformed =
            Context->StartTelemetry.d0_sys_mem_edge_performed;
        NTSTATUS edgeStatus;

        Context->StartTelemetry.tcm_reedge_entered = 1u;
        edgeStatus = AppleBcmWifiHwRearmSysMemDecoderForD0(Context);
        if (NT_SUCCESS(edgeStatus)) {
            AppleBcmWifiHwProbeTcmRamBase(
                Context, APPLE_BCM_WIFI_TCM_PROBE_AFTER_REEDGE);
            edgeStatus = AppleBcmWifiHwRefreshRamInfoAfterReset(Context);
        }

        Context->StartTelemetry.tcm_reedge_reset_asserted =
            Context->StartTelemetry.d0_sys_mem_reset_asserted;
        Context->StartTelemetry.tcm_reedge_performed =
            Context->StartTelemetry.d0_sys_mem_edge_performed;
        Context->StartTelemetry.d0_sys_mem_reset_asserted = savedAsserted;
        Context->StartTelemetry.d0_sys_mem_edge_performed = savedPerformed;
        Context->StartTelemetry.tcm_reedge_status = (int32_t)edgeStatus;

        if (!NT_SUCCESS(edgeStatus)) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "the pre-copy sys_mem edge failed (0x%08lx); refusing to "
                   "touch BAR2\n",
                   edgeStatus);
            AppleBcmWifiHwSamplePowerDomain(
                Context, APPLE_BCM_WIFI_POWER_SLOT_PREDOWNLOAD);
            Context->StartTelemetry.download_reached =
                APPLE_BCM_WIFI_DOWNLOAD_REFUSED_UNARMED;
            AppleBcmWifiHwPublishTelemetryAtSite(
                Context, APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_ENTRY, TRUE);
            return edgeStatus;
        }
        /* AppleBcmWifiHwRearmSysMemDecoderForD0() clears both gate flags on
         * entry; RefreshRamInfoAfterReset() restores TcmWindowProven, and the
         * decode flag is re-armed here on the same measured precondition the
         * route was granted on in the first place. */
        hw->TcmDecodeProven = TRUE;
    }
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_REEDGE_DONE, FALSE);

    AppleBcmWifiHwSamplePowerDomain(Context,
                                    APPLE_BCM_WIFI_POWER_SLOT_PREDOWNLOAD);
    Context->StartTelemetry.download_reached = APPLE_BCM_WIFI_DOWNLOAD_ARMED;
    AppleBcmWifiHwPublishTelemetryAtSite(
        Context, APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_ENTRY, TRUE);
    /* Gens 93 and 172 stopped with the publish above as their last record.
     * This rung's only job is to split "the ZwFlushKey above never returned"
     * from "the flush returned and the stall is beyond it". */
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_ARMED_PUBLISHED, FALSE);

    HW_LOG(DPFLTR_INFO_LEVEL,
           "downloading 0x%lx bytes of firmware to TCM+0x%08lx (reset vector "
           "0x%08lx)\n",
           FirmwareLength, hw->RamBase, resetVector);
    /*
     * THE GATE RUNS HERE, BEFORE THE IMAGE GOES IN. (0.65.0.0)
     *
     * Both probe points are non-destructive only at this instant: after the
     * copy, RamBase holds the entry vector and a posted write there would
     * corrupt the very thing the read-back verification exists to check. So
     * the two-ended proof is taken while TCM contents are don't-care, cached,
     * and every later backplane TCM READ is licensed by it.
     *
     * A refusal here is fail-closed and costs a code-10 devnode. The
     * alternative -- what 0.61 and 0.63 did -- is an external abort inside
     * TcmBackplaneCopyOut that takes the guest down and costs a six-minute
     * WinPE recovery.
     *
     * The copy itself is NOT gated on this: posted writes cannot abort, so
     * refusing the download on a failed probe would trade a survivable
     * diagnostic for a lost capability. The download proceeds; only the reads
     * that could kill the machine are withheld.
     */
    if (TcmSelectedBackend(Context) ==
        (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
        AppleBcmWifiHwMarkDownloadEntryStep(
            Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_ENTERED, FALSE);
        if (TcmBackplaneProveDecode(Context))
            Context->StartTelemetry.tcm_backplane_gate_state |=
                APPLE_BCM_WIFI_TCM_GATE_EARLY;
        else
            HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
                   "backplane TCM gate REFUSED at download entry. The image "
                   "will still be written -- posted writes cannot abort -- "
                   "but every backplane TCM READ is withheld this start. See "
                   "tcm_backplane_gate_state and both gate_status_post "
                   "words\n");
    }

    /*
     * ==================================================================
     * THE DOWNLOAD ROUTE DECISION. ONCE, HERE, RECEIPTED. (0.72.0.0)
     * ==================================================================
     *
     * Decided after the re-edge (the geometry below is final) and after the
     * two-ended gate (whose PROVEN verdict is precondition (2) of the
     * arming ladder -- see the direct-BAR2 block above the accessors). The
     * windowed backplane copy survives untouched as the fallback for every
     * boot that fails a rung, and download_route_detail names the rung.
     */
    hw->TcmDirectWriteArmed = FALSE;
    hw->DownloadMeasureArmed = FALSE;
    hw->DownloadWriteTicks = 0;
    hw->DownloadWriteBytes = 0;
    {
        uint32_t detail = APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_EVALUATED;
        uint32_t route = APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BACKPLANE;
        LARGE_INTEGER perfFrequency;

        (VOID)KeQueryPerformanceCounter(&perfFrequency);
        hw->PerfFrequency = (ULONG64)perfFrequency.QuadPart;

        if (TcmSelectedBackend(Context) ==
            (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BAR2) {
            /* The TcmBackplaneRoute=0 operator experiment: TcmInRange()'s
             * own gates carry the copy, exactly as before 0.72. */
            route = APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BAR2_BACKEND;
        } else if (TcmSelectedBackend(Context) ==
                   (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
            BOOLEAN arm = TRUE;

            hw->DownloadMeasureArmed = TRUE;
            if (AppleBcmWifiHwReadParameterUlong(
                    APPLE_BCM_WIFI_REG_TCM_DIRECT_DOWNLOAD, 1u) == 0u) {
                detail |= APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_KNOB_DISABLED;
                arm = FALSE;
            }
            if (Context->Bar2 == NULL) {
                detail |= APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_BAR2_UNMAPPED;
                arm = FALSE;
            }
            /* Unreachable-false today (the re-edge above returns on
             * failure), checked anyway: this rung is the measured event
             * that makes BAR2 decode on this part, and "every caller
             * upholds it today" is not a property the compiler enforces. */
            if (Context->StartTelemetry.tcm_reedge_performed == 0u &&
                Context->StartTelemetry.d0_sys_mem_edge_performed == 0u) {
                detail |= APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_EDGE_MISSING;
                arm = FALSE;
            }
            if ((Context->StartTelemetry.tcm_backplane_gate_state &
                 APPLE_BCM_WIFI_TCM_GATE_PROVEN) == 0u) {
                detail |= APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_GATE_UNPROVEN;
                arm = FALSE;
            }
            /* Stamp the ladder so far BEFORE the one-word probe: its own
             * rungs land in the same field as they complete. */
            Context->StartTelemetry.download_route_detail = detail;
            if (arm && TcmDirectProveBar2Decode(Context)) {
                hw->TcmDirectWriteArmed = TRUE;
                route = APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DIRECT_BAR2;
            }
            detail = Context->StartTelemetry.download_route_detail;
        }
        Context->StartTelemetry.download_route = route;
        Context->StartTelemetry.download_route_detail = detail;
        HW_LOG(DPFLTR_INFO_LEVEL,
               "download route %lu (detail 0x%04lx): %s\n", (ULONG)route,
               (ULONG)detail,
               route == APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DIRECT_BAR2
                   ? "direct BAR2 bulk posted writes (pcie.c:2064-2065)"
                   : route == APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BAR2_BACKEND
                         ? "BAR2 backend proper (TcmBackplaneRoute=0)"
                         : "windowed BAR0 backplane copy");
    }

    /* Stamped on BOTH sides of the copy, and on both verdicts coming back:
     * COPY_ENTERED -> nothing is the copy never completing (read the live
     * registry twice -- tcm_backplane_bytes_written advancing means slow,
     * frozen means wedged); COPY_RETURNED with download_step still 0 is the
     * copy REFUSING, which the FALSE branch below then names. */
    AppleBcmWifiHwMarkDownloadEntryStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_COPY_ENTERED, TRUE);
    {
        BOOLEAN imageCopied =
            TcmCopyIn(Context, hw->RamBase, Firmware, FirmwareLength);

        AppleBcmWifiHwMarkDownloadEntryStep(
            Context, APPLE_BCM_WIFI_DOWNLOAD_ENTRY_COPY_RETURNED, FALSE);
        if (!imageCopied) {
            HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
                   "firmware TCM copy out of range\n");
            /* goto, not return (0.72.0.0): every exit below the route
             * arming must pass through cleanup, which disarms the direct
             * write route and finalizes the download receipts. */
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto cleanup;
        }
    }

    /*
     * ==================================================================
     * THE RECEIPT THAT WAS NEVER WRITTEN. (0.47.0.0)
     * ==================================================================
     *
     * tcm_first_write_performed has been declared, documented and stamped to
     * ZERO since v9 -- and NOTHING IN THIS DRIVER HAS EVER SET IT TO ONE.
     * AppleBcmWifiHwRecordTcmPlan() clears it and its comment promises it
     * "stays 0 unless a store is genuinely issued"; the store side of that
     * promise does not exist. The field has read 0 on every record ever
     * taken, whether or not 2.27 MB went out over BAR2.
     *
     * MEASURED 2026-08-06: that dead field was read as proof that the copy
     * had not started, which put the fault before the first write. It is not
     * evidence of anything. The posted writes are silent by construction, so
     * "the copy ran" and "the copy did not run" look identical from the old
     * record -- which is precisely the ambiguity this field was invented to
     * remove.
     *
     * Stamped HERE, after the copy returns and BEFORE the read-back, and
     * flushed. Posted writes cannot fault, so reaching this line means the
     * whole image went out; the very next thing is the read that has ended
     * this machine every time. So a record with 1 here and readback_ok 0
     * says "the image was written and the aperture died on the read", and a
     * record with 0 says "the copy itself did not complete". Those are
     * different failures and they have been indistinguishable until now.
     */
    Context->StartTelemetry.tcm_first_write_performed = 1u;
    AppleBcmWifiHwMarkDownloadStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_STEP_IMAGE_COPIED);

    /*
     * READ IT BACK. "A read-back check of one word after the image copy would
     * have caught this on day one" -- and it would have: posted writes into a
     * dead aperture are silent, and only a read ever complains.
     *
     * Two words, the first and the last, because a window that is present but
     * too SHORT (which is what 0x84 = 0x19000000 produces: decode stops dead
     * at 0x200000, exactly RamBase) loses the tail while the head lands.
     * Checking only the first word would have missed that case entirely.
     */
    {
        ULONG firstWord = 0;
        ULONG lastWord = 0;
        ULONG expectedFirst = resetVector;
        ULONG lastOffset = hw->RamBase + ((FirmwareLength - 4u) & ~3u);
        ULONG expectedLast =
            (ULONG)Firmware[(FirmwareLength - 4u) & ~3u] |
            ((ULONG)Firmware[((FirmwareLength - 4u) & ~3u) + 1u] << 8) |
            ((ULONG)Firmware[((FirmwareLength - 4u) & ~3u) + 2u] << 16) |
            ((ULONG)Firmware[((FirmwareLength - 4u) & ~3u) + 3u] << 24);

        (VOID)TcmRead32(Context, hw->RamBase, &firstWord);
        (VOID)TcmRead32(Context, lastOffset, &lastWord);
        Context->StartTelemetry.firmware_image_readback_first =
            (uint32_t)firstWord;
        Context->StartTelemetry.firmware_image_readback_last =
            (uint32_t)lastWord;
        if (firstWord != expectedFirst || lastWord != expectedLast) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "the firmware image did NOT land in TCM: first word reads "
                   "0x%08lx (expected 0x%08lx), last word at TCM+0x%08lx "
                   "reads 0x%08lx (expected 0x%08lx). The copy reported "
                   "success because PCIe writes are posted. Do not release "
                   "the CA7 into this\n",
                   firstWord, expectedFirst, lastOffset, lastWord,
                   expectedLast);
            Context->StartTelemetry.firmware_signed_step =
                (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_IMAGE_NOT_RESIDENT;
            /* The two words are the whole diagnosis on this path; flush them
             * rather than relying on a caller to publish later. */
            AppleBcmWifiHwPublishTelemetryAtSite(
                Context, APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_ENTRY, TRUE);
            status = STATUS_DEVICE_NOT_READY;
            goto cleanup;
        }
        Context->StartTelemetry.firmware_image_readback_ok = 1u;
        AppleBcmWifiHwMarkDownloadStep(
            Context, APPLE_BCM_WIFI_DOWNLOAD_STEP_READBACK_VERIFIED);
    }

    /*
     * "reset last 4 bytes of RAM address. to be used for shared area. This
     * identifies when FW is running" (pcie.c:2071-2075):
     *     brcmf_pcie_write_ram32(devinfo, ci->ramsize - 4, 0);
     * where write_ram32(offset) == write_tcm32(rambase + offset).
     */
    sharedAddressWordOffset = hw->RamBase + hw->RamSize - 4u;
    if (!TcmWrite32(Context, sharedAddressWordOffset, 0)) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "cannot zero the shared-address word at the top of RAM\n");
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto cleanup;
    }
    /*
     * THE RUNG THAT WAS NEVER ON THE LADDER (0.57.0.0). PHANTOM #9.
     *
     * APPLE_BCM_WIFI_DOWNLOAD_STEP_SHARED_WORD_ZEROED has existed since 0.49
     * as step 3 of an ORDERED ladder whose whole contract is "each is stamped
     * once its step has COMPLETED, so the record names the last thing that
     * finished". Nothing ever stamped it. download_step therefore jumped 2 ->
     * 4, and a download that died anywhere between the read-back and the
     * trailer reported download_step 2 -- which a reader would place at the
     * shared-word zeroing, when it could have been anywhere in a span that
     * also contains the NVRAM strip, the placement and the random seed.
     *
     * A missing rung is worse than a missing field: the field's absence is
     * visible, the rung's absence silently relabels every failure below it.
     *
     * MEASURED, and this is what caught it: 0.56 gen 98's publish_site_history
     * read 16 11 11 11 12 11 11 -- FIVE download-step publishes for a
     * six-rung ladder, matching the five AppleBcmWifiHwMarkDownloadStep call
     * sites exactly. The trace counted the rungs and found one missing.
     */
    AppleBcmWifiHwMarkDownloadStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_STEP_SHARED_WORD_ZEROED);

    /* ======================================================================
     * Steps 4-7 of drivers/AppleBcmWifi/README.md's "Signed boot":
     * strip/pad the NVRAM and place it at top-of-RAM with its
     * complement-length token, add the 0x100 cryptographic random-seed rTLV,
     * add the signature / zeroed 0x28 verification area / memory map /
     * terminal rTLV, and clear the unused TCM between the image and the
     * trailer.
     *
     * BEFORE 2026-08-01 NONE OF THIS EXISTED. The NVRAM was pushed as the
     * raw newline-separated TEXT file with a token computed from its
     * unstripped length, and the seed, the signature, the verification area,
     * the memory map and the terminator were absent entirely. The firmware
     * was released into a RAM image no signed bootloader could accept, which
     * is exactly what "the image was copied, the CA7 was released, and
     * nothing ever published" looked like from outside.
     * ====================================================================== */
    if (Nvram == NULL || NvramLength == 0) {
        /* The caller only reaches here with a manifest-verified NVRAM, so
         * this is a programming error rather than a configuration one. */
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "no NVRAM supplied; brcmfmac would skip the whole footer "
               "construction here (pcie.c:2078-2090) and this part will not "
               "boot without it\n");
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_NVRAM_FIT;
        status = STATUS_INVALID_PARAMETER;
        goto cleanup;
    }

    {
        const UCHAR *nvramSource = Nvram;
        ULONG nvramSourceLength = NvramLength;
        PUCHAR augmentedNvram = NULL;
        SIZE_T nvramCapacity;
        uint32_t nvramDetail = 0;

        /*
         * Apple board NVRAM files omit macaddr=, and the BCM4378
         * (shikoku-X3.trx) and BCM4387 (madagascar.trx) firmware trap with
         * wlc_bmac_attach err=21 if neither wl0_macaddr, macaddr, nor
         * il0macaddr is present. Inject macaddr= from ProvisionedMacAddress
         * (or a random locally-administered unicast fallback) when absent.
         */
        if ((Context->ChipCommonId & 0xffffu) == APPLE_BCM_WIFI_CHIP_ID_4378 ||
            (Context->ChipCommonId & 0xffffu) == APPLE_BCM_WIFI_CHIP_ID_4387) {
            BOOLEAN hasMacAddr = FALSE;
            ULONG scan;

            for (scan = 0; scan + 8u <= NvramLength; scan++) {
                if (Nvram[scan] == 'm' && Nvram[scan + 1u] == 'a' &&
                    Nvram[scan + 2u] == 'c' && Nvram[scan + 3u] == 'a' &&
                    Nvram[scan + 4u] == 'd' && Nvram[scan + 5u] == 'd' &&
                    Nvram[scan + 6u] == 'r' && Nvram[scan + 7u] == '=') {
                    hasMacAddr = TRUE;
                    break;
                }
            }
            if (!hasMacAddr) {
                static const char hexDigits[] = "0123456789abcdef";
                static const UCHAR zeroMac[6] = {0};
                static const UCHAR bcastMac[6] = {0xff, 0xff, 0xff,
                                                  0xff, 0xff, 0xff};
                UCHAR mac[6] = {0};
                ULONG macMalformed = 0;
                BOOLEAN haveMac = FALSE;

                if (AppleBcmWifiHwReadParameterBinaryExact(
                        L"ProvisionedMacAddress", mac, 6u, &macMalformed) &&
                    (mac[0] & 1u) == 0u &&
                    !RtlEqualMemory(mac, zeroMac, 6u) &&
                    !RtlEqualMemory(mac, bcastMac, 6u)) {
                    haveMac = TRUE;
                } else if (NT_SUCCESS(BCryptGenRandom(
                               NULL, mac, 6u,
                               BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
                    mac[0] = (UCHAR)((mac[0] & 0xfeu) | 0x02u);
                    haveMac = TRUE;
                }
                if (haveMac) {
                    /* "\nmacaddr=xx:xx:xx:xx:xx:xx\n" = 27 bytes. */
                    augmentedNvram = (PUCHAR)ExAllocatePool2(
                        POOL_FLAG_NON_PAGED, (SIZE_T)NvramLength + 32u,
                        APPLE_BCM_WIFI_POOL_TAG);
                    if (augmentedNvram != NULL) {
                        ULONG pos = NvramLength;
                        ULONG bi;

                        RtlCopyMemory(augmentedNvram, Nvram, NvramLength);
                        augmentedNvram[pos++] = '\n';
                        RtlCopyMemory(augmentedNvram + pos, "macaddr=", 8u);
                        pos += 8u;
                        for (bi = 0; bi < 6u; bi++) {
                            augmentedNvram[pos++] =
                                (UCHAR)hexDigits[(mac[bi] >> 4) & 0xfu];
                            augmentedNvram[pos++] =
                                (UCHAR)hexDigits[mac[bi] & 0xfu];
                            if (bi < 5u)
                                augmentedNvram[pos++] = ':';
                        }
                        augmentedNvram[pos++] = '\n';
                        nvramSource = augmentedNvram;
                        nvramSourceLength = pos;
                    }
                }
            }
        }

        nvramCapacity =
            (SIZE_T)APPLE_BCM_WIFI_NVRAM_STRIP_CAPACITY(nvramSourceLength);
        strippedNvram = (PUCHAR)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, nvramCapacity, APPLE_BCM_WIFI_POOL_TAG);
        if (strippedNvram == NULL) {
            if (augmentedNvram != NULL)
                ExFreePoolWithTag(augmentedNvram, APPLE_BCM_WIFI_POOL_TAG);
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto cleanup;
        }

        if (!AppleBcmWifiNvramStrip(nvramSource, nvramSourceLength,
                                    strippedNvram, nvramCapacity,
                                    &strippedNvramLength, &nvramDetail)) {
            if (augmentedNvram != NULL)
                ExFreePoolWithTag(augmentedNvram, APPLE_BCM_WIFI_POOL_TAG);
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "cannot prepare the NVRAM image (detail %lu). "
                   "brcmf_fw_nvram_strip() (firmware.c:395-448) turns the "
                   "staged \"<var>=<value>\\n\" text into NUL-separated "
                   "records padded to a 4-byte boundary with a "
                   "complement-length token; the firmware cannot parse the "
                   "raw file\n",
                   (ULONG)nvramDetail);
            Context->StartTelemetry.nvram_detail = nvramDetail;
            Context->StartTelemetry.firmware_signed_step =
                (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_NVRAM_STRIP;
            status = STATUS_INVALID_IMAGE_FORMAT;
            goto cleanup;
        }
        if (augmentedNvram != NULL)
            ExFreePoolWithTag(augmentedNvram, APPLE_BCM_WIFI_POOL_TAG);
        Context->StartTelemetry.nvram_detail = nvramDetail;
        Context->StartTelemetry.nvram_stripped_length = strippedNvramLength;
        HW_LOG(DPFLTR_INFO_LEVEL,
               "NVRAM: 0x%lx bytes of source text -> 0x%lx bytes of "
               "NUL-separated records, padded, with the complement-length "
               "token in the last word\n",
               nvramSourceLength, (ULONG)strippedNvramLength);
    }

    /*
     * The seed. get_random_bytes() upstream (pcie.c:1966); a failure is a
     * refusal, never a weaker source -- "Never retry by removing the
     * signature or weakening security" applies to the seed as well, since the
     * seed is what the signed bootloader mixes into its PRNG.
     */
    {
        NTSTATUS seedStatus =
            BCryptGenRandom(NULL, seed, (ULONG)sizeof(seed),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG);

        Context->StartTelemetry.firmware_seed_status = (int32_t)seedStatus;
        if (!NT_SUCCESS(seedStatus)) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "BCryptGenRandom failed (0x%08lx); refusing to seed the "
                   "firmware with anything weaker\n",
                   seedStatus);
            Context->StartTelemetry.firmware_signed_step =
                (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_SEED_RNG;
            status = seedStatus;
            goto cleanup;
        }
    }

    /*
     * THE SEED REPLAY KNOB, AND THE SEED ON THE RECORD (0.67.0.0).
     *
     * MEASURED (the v39 five-boot diff): signed boot completes 2-in-7 with
     * byte-identical recorded inputs; the seed is the ONLY host-side input
     * that varies per boot, and until now it was represented only by the RNG
     * call's NTSTATUS. So: BCryptGenRandom above runs and stamps its status
     * on every boot -- a real measurement, forced or not -- then a
     * well-formed FwSeedOverride REPLACES the bytes and says so, and the
     * bytes that will actually reach the trailer builder are copied into the
     * record in full. If seed content decides acceptance, replaying a
     * recorded seed decides the question in two boots with no rebuild.
     */
    {
        ULONG overrideMalformed = 0;

        if (AppleBcmWifiHwReadParameterBinaryExact(
                APPLE_BCM_WIFI_REG_FW_SEED_OVERRIDE, seed,
                (ULONG)sizeof(seed), &overrideMalformed)) {
            Context->StartTelemetry.firmware_seed_state |=
                APPLE_BCM_WIFI_SEED_STATE_FORCED;
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "%ws is in force: the signed-boot seed is REPLAYED from "
                   "the registry, not random. firmware_seed_state carries "
                   "FORCED so this boot can never be read as organic\n",
                   APPLE_BCM_WIFI_REG_FW_SEED_OVERRIDE);
        } else if (overrideMalformed != 0) {
            Context->StartTelemetry.firmware_seed_state |=
                APPLE_BCM_WIFI_SEED_STATE_OVERRIDE_MALFORMED;
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "%ws exists and was REFUSED (not REG_BINARY of exactly "
                   "0x%x bytes); proceeding on the RNG seed. The record says "
                   "so -- a knob believed set and not in force has cost a "
                   "measurement before\n",
                   APPLE_BCM_WIFI_REG_FW_SEED_OVERRIDE,
                   APPLE_BCM_WIFI_RANDOM_SEED_LENGTH);
        }

        /* The exact bytes handed to the trailer builder below -- after any
         * override -- so the record holds what reached TCM. RECORDED is the
         * companion bit that keeps 256 zero bytes from reading as a seed. */
        RtlCopyMemory(Context->StartTelemetry.firmware_seed_words, seed,
                      sizeof(Context->StartTelemetry.firmware_seed_words));
        Context->StartTelemetry.firmware_seed_state |=
            APPLE_BCM_WIFI_SEED_STATE_RECORDED;
    }

    /*
     * Lay the whole trailer out and render it. The layout is a pure function
     * (AppleBcmWifiSignedBoot.c) whose every address and footer word is
     * pinned byte-for-byte by tests/AppleBcmWifiSignedBootTests.c against the
     * real staged blobs, so what reaches TCM here has already been checked
     * against the reference at build time rather than at boot time.
     */
    trailerCapacity = (SIZE_T)strippedNvramLength +
                      APPLE_BCM_WIFI_RANDOM_SEED_LENGTH +
                      APPLE_BCM_WIFI_VSTATUS_SIZE +
                      APPLE_BCM_WIFI_MEMMAP_SIZE + (SIZE_T)SignatureLength +
                      3u + 5u * APPLE_BCM_WIFI_RTLV_FOOTER_SIZE;
    trailer = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, trailerCapacity,
                                      APPLE_BCM_WIFI_POOL_TAG);
    if (trailer == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto cleanup;
    }

    if (!AppleBcmWifiBuildFirmwareFooters(
            hw->RamBase, hw->RamSize, FirmwareLength, strippedNvram,
            strippedNvramLength, seed, (uint32_t)sizeof(seed), Signature,
            SignatureLength, trailer, trailerCapacity, &layout)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "cannot lay out the signed-boot trailer: substep %lu refused "
               "(RAM [0x%08lx,+0x%08lx), image 0x%lx, NVRAM 0x%lx, signature "
               "0x%lx, heap [0x%08lx,0x%08lx))\n",
               (ULONG)layout.failed_step, hw->RamBase, hw->RamSize,
               FirmwareLength, (ULONG)strippedNvramLength, SignatureLength,
               (ULONG)layout.heap_start, (ULONG)layout.heap_end);
        Context->StartTelemetry.firmware_signed_step = layout.failed_step;
        Context->StartTelemetry.firmware_boot_path = layout.boot_path;
        Context->StartTelemetry.firmware_heap_start = layout.heap_start;
        Context->StartTelemetry.firmware_heap_end = layout.heap_end;
        status = STATUS_INVALID_IMAGE_FORMAT;
        goto cleanup;
    }

    Context->StartTelemetry.firmware_boot_path = layout.boot_path;
    Context->StartTelemetry.firmware_trailer_address = layout.address;
    Context->StartTelemetry.firmware_trailer_length = layout.image_length;
    Context->StartTelemetry.firmware_seed_address = layout.seed_address;
    Context->StartTelemetry.firmware_signature_address =
        layout.signature_address;
    Context->StartTelemetry.firmware_vstatus_address = layout.vstatus_address;
    Context->StartTelemetry.firmware_memmap_address = layout.memmap_address;
    Context->StartTelemetry.firmware_heap_start = layout.heap_start;
    Context->StartTelemetry.firmware_heap_end = layout.heap_end;

    HW_LOG(DPFLTR_INFO_LEVEL,
           "signed-boot trailer at TCM+0x%08lx..0x%08lx (%s): nvram+0x%08lx "
           "seed+0x%08lx sig+0x%08lx vstatus+0x%08lx memmap+0x%08lx, "
           "bootloader heap [0x%08lx,0x%08lx)\n",
           (ULONG)layout.address, (ULONG)(layout.ram_base + layout.ram_size),
           layout.boot_path == (uint32_t)APPLE_BCM_WIFI_BOOT_PATH_SIGNED
               ? "SIGNED"
               : "seed only -- UNSIGNED",
           (ULONG)layout.nvram_address, (ULONG)layout.seed_address,
           (ULONG)layout.signature_address, (ULONG)layout.vstatus_address,
           (ULONG)layout.memmap_address, (ULONG)layout.heap_start,
           (ULONG)layout.heap_end);

    if (!TcmCopyIn(Context, layout.image_address, trailer,
                   layout.image_length)) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "signed-boot trailer TCM copy out of range\n");
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_TCM_TRAILER_COPY;
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto cleanup;
    }

    /* Step 7. pcie.c:2094-2100. */
    if (!TcmZero(Context, layout.clear_address, layout.clear_length)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "cannot clear the unused TCM at TCM+0x%08lx+0x%lx\n",
               (ULONG)layout.clear_address, (ULONG)layout.clear_length);
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_TCM_CLEAR;
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto cleanup;
    }

    /* Make every TCM store visible before the CPU is released. */
    KeMemoryBarrier();

    /*
     * Sample the top-of-RAM word BEFORE the CA7 is released
     * (pcie.c:2102-2104). It currently holds the NVRAM length token that the
     * stripped image put there, and the poll below terminates on "this word
     * CHANGED", so sampling it after the release would race the firmware:
     * if the firmware published before the sample, the loop would compare
     * against the already-published value and spin to the full timeout.
     *
     * That race was real in this driver until 2026-08-01 -- the read used to
     * sit AFTER AppleBcmWifiCoreReset().
     */
    if (!TcmRead32(Context, sharedAddressWordOffset, &sharedAddressWritten)) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto cleanup;
    }
    Context->StartTelemetry.firmware_shared_word_written = sharedAddressWritten;
    AppleBcmWifiHwMarkDownloadStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_STEP_TRAILER_BUILT);
    sharedAddress = sharedAddressWritten;

    /*
     * Step 8: "Release CA7 according to the signed footer; do not force an
     * ordinary reset vector when the footer requests the signed path."
     *
     * brcmf_chip_{cr4,ca7}_set_active() (chip.c:1339-1377) both do:
     * ops->activate(ctx, pub, rstvec) then resetcore(arm, CPUHALT, 0, 0). For
     * the PCIe bus the activate op is brcmf_pcie_buscore_activate()
     * (pcie.c:2252-2259), which is:
     *
     *     if (!devinfo->skip_reset_vector)
     *             brcmf_pcie_write_tcm32(devinfo, 0, rstvec);
     *
     * TCM offset ZERO -- the base of the BAR2 aperture -- NOT rambase.
     * write_tcm32() takes a raw aperture offset, whereas write_ram32() is the
     * one that adds rambase; activate uses the former.
     *
     * The `skip_reset_vector` guard is set by brcmf_pcie_add_signature()
     * (pcie.c:2015) and is the whole point of step 8: on the signed path the
     * bootloader in ROM owns entry, and overwriting TCM offset 0 with the
     * image's first word steers the CA7 straight past the verification the
     * signature exists for. This driver used to write it unconditionally.
     */
    if (layout.skip_reset_vector) {
        HW_LOG(DPFLTR_INFO_LEVEL,
               "signed path: NOT forcing reset vector 0x%08lx at TCM+0; the "
               "signed footer owns entry (pcie.c:2015, :2252-2259)\n",
               resetVector);
    } else if (!hw->ArmIsCa7) {
        NTSTATUS rstStatus = STATUS_SUCCESS;

        if (TcmSelectedBackend(Context) ==
            (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
            rstStatus = AppleBcmWifiBackplaneWrite32(
                Context, hw->TcmBackplaneBase, resetVector);
        } else if (Context->Bar2 != NULL && Context->Bar2Length >= 4u) {
            if (!HwBarGateOpen(Context))
                rstStatus = STATUS_POWER_STATE_INVALID;
            else
                HwWrite32(Context, Context->Bar2, 0u, resetVector);
        } else {
            rstStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (!NT_SUCCESS(rstStatus)) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "failed to write CR4 reset vector 0x%08lx at TCM+0 (0x%08lx)\n",
                   resetVector, rstStatus);
            Context->StartTelemetry.firmware_signed_step =
                (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_RESET_VECTOR;
            status = rstStatus;
            goto cleanup;
        }
        HW_LOG(DPFLTR_INFO_LEVEL,
               "unsigned CR4 path: wrote reset vector 0x%08lx to TCM+0\n",
               resetVector);
    } else if (!TcmWrite32(Context, 0u, resetVector)) {
        /*
         * EXPECTED TO REFUSE ON THIS PART (0.41.0.0). MEASURED 2026-08-06
         * with the aperture proven open in m1n1: BAR2+0x000000 and
         * BAR2+0x100000 abort while BAR2+0x200000 upward returns SRAM. TCM
         * offset 0 is outside the decode, so upstream's unconditional
         * write_tcm32(0, rstvec) would be a posted write into nothing.
         * Refusing is correct; the signed footer owns entry on this part and
         * takes the branch above.
         */
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "refusing to write the reset vector at TCM offset 0: measured "
               "on this part, the aperture does not decode below RamBase "
               "even when it is fully open. An unsigned image cannot be "
               "entered this way here\n");
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_RESET_VECTOR;
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto cleanup;
    }
    KeMemoryBarrier();

    /* So that a Signaled Target Abort found after the release is evidence
     * about the release, not a leftover from bring-up. */
    AppleBcmWifiHwClearLatchedPciErrors(Context);
    /* And so that a lost BAR2 window can be told from a lost aperture. The
     * device is provably healthy at this instant: the whole image just went
     * through BAR2. */
    AppleBcmWifiHwSnapshotVendorWindows(Context);

    bootInterruptsBefore = InterlockedCompareExchange(&hw->InterruptsClaimed,
                                                      0, 0);
    Context->StartTelemetry.firmware_boot_interrupts_before =
        (uint32_t)bootInterruptsBefore;
    Context->StartTelemetry.firmware_boot_interrupts_after =
        (uint32_t)bootInterruptsBefore;
    Context->StartTelemetry.firmware_boot_interrupt_observed = 0u;

    AppleBcmWifiHwSamplePostRelease(Context, FALSE);
    AppleBcmWifiHwCaptureArmCoreState(
        Context, APPLE_BCM_WIFI_ARM_SLOT_BEFORE_RELEASE);
    status = AppleBcmWifiCoreReset(Context, hw->ArmCore.wrapper_address,
                                   APPLE_BCM_WIFI_ARMCR4_IOCTL_CPUHALT, 0, 0);
    /*
     * Captured whether or not CoreReset() claimed success. It verifies that
     * RESET_CTL cleared but discards the read-back of its final IOCTL write,
     * so "the release returned STATUS_SUCCESS" and "the core is running" are
     * not the same statement -- and the difference between them is exactly
     * what SIGNED_STEP_NO_COMPLETION_SIGNAL leaves ambiguous.
     */
    AppleBcmWifiHwCaptureArmCoreState(
        Context, APPLE_BCM_WIFI_ARM_SLOT_AFTER_RELEASE);
    AppleBcmWifiHwMarkDownloadStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_STEP_CA7_RELEASE_ISSUED);
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "could not release the ARM core (0x%08lx)\n",
               status);
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_ARM_RELEASE;
        goto cleanup;
    }
    HW_LOG(DPFLTR_INFO_LEVEL, "%s",
           "ARM released; waiting for the firmware to publish its shared-info "
           "address\n");
    /* The last marker before a five-second poll. A record stopping here says
     * the core was released and the firmware never answered -- which is a
     * firmware/entry problem, not an aperture one, and the first time this
     * driver will have been able to say so. */
    AppleBcmWifiHwMarkDownloadStep(
        Context, APPLE_BCM_WIFI_DOWNLOAD_STEP_WAIT_ENTERED);

    /*
     * Wait for the firmware to overwrite the top-of-RAM word with its
     * shared-info address (pcie.c:2107-2122): poll every 50 ms up to
     * BRCMF_PCIE_FW_UP_TIMEOUT (5000 ms).
     */
    /*
     * The termination condition is "the word CHANGED from what the host left
     * there", not "the word looks plausible":
     *
     *     sharedram_addr = sharedram_addr_written;
     *     while ((sharedram_addr == sharedram_addr_written) && loop_counter) {
     *             msleep(50);
     *             sharedram_addr = read_ram32(ramsize - 4);
     *     }
     * (pcie.c:2109-2118, with sharedram_addr_written sampled at :2101-2103
     * AFTER the NVRAM copy and the footer construction).
     *
     * The plausibility test that used to serve as the loop condition worked
     * only by accident: the NVRAM length token's high half is ~count, which
     * always happens to exceed Bar2Length. Sampling the written value makes
     * that explicit -- and note the bound below is rambase+ramsize
     * (pcie.c:2123-2130), not the whole 16 MiB BAR2 aperture the old check
     * allowed.
     */
    /*
     * ==================================================================
     * THE COMPLETION POLL, REWRITTEN FOR A DEVICE THAT MAY LEAVE THE BUS.
     * ==================================================================
     *
     * brcmfmac's version is four lines (pcie.c:2107-2122): msleep(50), read
     * ram32(ramsize - 4), repeat a hundred times. It is safe THERE because a
     * read of a non-responding endpoint returns 0xffffffff and the loop just
     * sees a value it does not like.
     *
     * It is not safe HERE. MEASURED 2026-08-01 (0.13.0.0): after the signed
     * CA7 release the first such read took a synchronous external abort
     * (ESR 0x92000010, DFSC 0x10) at Bar2 + 0x4dfffc, and guarded EL2 probes
     * showed BAR0 and BAR2 BOTH dead -- the whole function had left the bus.
     * An external abort cannot be caught by any driver-side construct, so the
     * only defence is to not issue the access.
     *
     * So each iteration climbs a ladder, cheapest and safest first, and stops
     * at the first rung that says no:
     *
     *   1. Config space (terminated by the ROOT COMPLEX, never by the
     *      endpoint, so it cannot abort the way a BAR read can). Is the
     *      function present, is the link up, is memory decode on, does BAR2
     *      still hold the base the OS assigned?
     *   2. BAR0 ChipCommon chipid through the fixed aperture -- a core
     *      register in the always-on backplane, not SRAM.
     *   3. Only then the top-of-RAM word in BAR2.
     *
     * And before any of it, a settle: the device is coming out of reset and
     * running a signed bootloader, and upstream's implicit 50 ms is not a
     * number anyone chose for this part.
     *
     * DEVIATION, STATED: a device that never comes back produces
     * STATUS_DEVICE_NOT_READY with the liveness verdict recorded, where
     * brcmfmac would have produced -ENODEV after a hundred harmless reads.
     * The observable outcome is the same; the difference is that this one
     * does not risk the machine to get there.
     */
    /*
     * REAL ELAPSED TIME (0.61.0.0). firmware_wait_ms is arithmetic --
     * FW_SETTLE_MS + iterations * FW_POLL_INTERVAL_MS -- so it is quantised
     * to 50 ms, nominal rather than measured, and excludes the per-iteration
     * TcmRead32 cost entirely. Every success reads exactly 1000, which makes
     * a repeated-boot run produce a constant instead of the distribution of
     * firmware start-up time it is being run to measure. This is the clock.
     */
    waitStart100ns = KeQueryInterruptTime();
    Context->StartTelemetry.firmware_settle_ms = APPLE_BCM_WIFI_FW_SETTLE_MS;
    AppleBcmWifiStallMs(APPLE_BCM_WIFI_FW_SETTLE_MS);

    /*
     * The wait bound is a Parameter because the publish latency of this
     * part's SIGNED boot has never been measured -- see the note on
     * APPLE_BCM_WIFI_REG_FW_UP_TIMEOUT in AppleBcmWifiHardware.h. Clamped so
     * a typo cannot produce a zero-iteration poll or an unbounded one.
     */
    {
        ULONG timeoutMs = AppleBcmWifiHwReadParameterUlong(
            APPLE_BCM_WIFI_REG_FW_UP_TIMEOUT, APPLE_BCM_WIFI_FW_UP_TIMEOUT_MS);

        if (timeoutMs < 1000u)
            timeoutMs = 1000u;
        if (timeoutMs > 60000u)
            timeoutMs = 60000u;
        if (timeoutMs != APPLE_BCM_WIFI_FW_UP_TIMEOUT_MS)
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "%ws overrides the firmware-up wait: %lu ms (default %u)\n",
                   APPLE_BCM_WIFI_REG_FW_UP_TIMEOUT, timeoutMs,
                   APPLE_BCM_WIFI_FW_UP_TIMEOUT_MS);
        attempts = timeoutMs / APPLE_BCM_WIFI_FW_POLL_INTERVAL_MS;
        /*
         * THE VALUE THAT WAS USED, beside the result it produced. FwUpTimeoutMs
         * is read into a local and clamped; without this a 60000 ms retest
         * whose record shows a failure cannot be told from one where the knob
         * never took effect. This driver has been caught by a knob believed
         * set and not in force before.
         */
        Context->StartTelemetry.firmware_wait_timeout_ms = (uint32_t)timeoutMs;
    }
    liveness = (uint32_t)APPLE_BCM_WIFI_LIVENESS_UNKNOWN;
    for (attempt = 0; attempt < attempts; attempt++) {
        LONG bootInterruptsAfter;

        Context->StartTelemetry.firmware_poll_iterations = attempt + 1u;

        /* Newer firmware signals boot with MSI and may clear MAILBOXINT before
         * the ISR samples it. Wait for the delivery edge KMDF/AIC observed;
         * this is the missing ordering guarantee in the old pre-connect boot. */
        bootInterruptsAfter =
            InterlockedCompareExchange(&hw->InterruptsClaimed, 0, 0);
        Context->StartTelemetry.firmware_boot_interrupts_after =
            (uint32_t)bootInterruptsAfter;
        /*
         * ==============================================================
         * THE POLL IS NO LONGER GATED ON AN MSI. (0.52.0.0)
         * ==============================================================
         *
         * This used to `continue` whenever no new boot interrupt had been
         * counted -- so the top-of-RAM read below was reached ONLY if an MSI
         * had arrived. On this platform no MSI has ever arrived:
         * InterruptCount is 0 in every telemetry record ever taken, for both
         * functions of this die, and the Bluetooth transport works only
         * because a poll timer drains its ring.
         *
         * So the loop span its full timeout without ever reading the word it
         * exists to watch, and reported "the firmware did not publish a
         * shared-info address". MEASURED 2026-08-06, 0.51 gen 68:
         * firmware_liveness_at_failure = 0 == LIVENESS_UNKNOWN, its
         * initialiser -- because the probe below was never reached either.
         * The firmware may have been running and publishing for a full minute
         * with nothing looking at it.
         *
         * brcmfmac polls this word on a timer and does not wait on an
         * interrupt (pcie.c:2109-2118). The MSI is now an observation, not a
         * precondition.
         */
        if (bootInterruptsAfter > bootInterruptsBefore)
            Context->StartTelemetry.firmware_boot_interrupt_observed = 1u;

        liveness = AppleBcmWifiHwProbeLiveness(Context);
        /* The liveness gate protects BAR2. The backplane route issues no BAR2
         * transaction and fails its own config write if the function is gone,
         * so it must not be held behind it -- the same over-broad gate 0.51
         * narrowed downstream, which this loop reached first. */
        if (!AppleBcmWifiLivenessPermitsBarAccess(liveness) &&
            TcmSelectedBackend(Context) !=
                (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
            if (!livenessLost) {
                livenessLost = TRUE;
                HW_LOG(DPFLTR_ERROR_LEVEL,
                       "boot MSI arrived, but config-space liveness %lu does "
                       "not permit a BAR2 read (vendor/device 0x%08lx, "
                       "cmd/status 0x%08lx, BAR2 base 0x%08lx, link status "
                       "0x%04lx); waiting without touching BAR2\n",
                       (ULONG)liveness,
                       (ULONG)Context->StartTelemetry
                           .firmware_config_vendor_device,
                       (ULONG)Context->StartTelemetry
                           .firmware_config_command_status,
                       (ULONG)Context->StartTelemetry
                           .firmware_config_bar2_base,
                       (ULONG)Context->StartTelemetry.firmware_link_status);
            }
            AppleBcmWifiStallMs(APPLE_BCM_WIFI_FW_POLL_INTERVAL_MS);
            continue;
        }

        /* The AIC-delivered boot MSI and live config-space function make the
         * native upstream top-of-RAM poll safe to enter. */
        if (!TcmRead32(Context, sharedAddressWordOffset, &sharedAddress)) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto cleanup;
        }
        if (sharedAddress != sharedAddressWritten)
            break;
        AppleBcmWifiStallMs(APPLE_BCM_WIFI_FW_POLL_INTERVAL_MS);
    }
    Context->StartTelemetry.firmware_shared_word_last = sharedAddress;
    Context->StartTelemetry.firmware_liveness_at_failure = liveness;
    Context->StartTelemetry.firmware_wait_elapsed_100ns =
        KeQueryInterruptTime() - waitStart100ns;
    /* DERIVED, not measured -- kept for continuity with older records. See
     * firmware_wait_elapsed_100ns above and firmware_poll_iterations. */
    Context->StartTelemetry.firmware_wait_ms =
        APPLE_BCM_WIFI_FW_SETTLE_MS +
        (attempt >= attempts ? attempts : attempt + 1u) *
            APPLE_BCM_WIFI_FW_POLL_INTERVAL_MS;

    /*
     * ==================================================================
     * THE DIAGNOSTICS RUN BEFORE THE VERDICTS, NOT AFTER THEM. (0.58.0.0)
     * ==================================================================
     *
     * PHANTOM #10, and it is a REACHABILITY phantom rather than a value one.
     *
     * This block used to sit BELOW the three `goto cleanup` branches that
     * follow. Every one of them fires only on `attempt >= attempts` -- the
     * timeout -- and every one of them returns STATUS_DEVICE_NOT_READY. So
     * the two reads that exist SPECIFICALLY to explain a timeout were
     * unreachable on the timeout path, and reachable only when there was
     * nothing to explain.
     *
     * MEASURED 2026-08-06, gens 97 and 98: post_release_sampled came back 1
     * -- BEFORE_TAKEN alone. Not AFTER_TAKEN, not VSTATUS_READ. The gate
     * below passes unconditionally on the backplane route, so the block was
     * not skipped by its gate; execution never got to it. firmware_vstatus
     * reading forty zero bytes and post_release_changed reading 0 on both
     * runs are therefore UNREAD, not measured -- the sentinel mistake for the
     * tenth time, three lines under a comment written about the ninth.
     *
     * The SRAM diff is the one measurement that says whether the CA7 executed
     * AT ALL after a release we can now prove landed (arm_ioctl 0x21 -> 0x01,
     * arm_state_valid 0xF on both failing runs). Losing it on exactly the
     * runs that fail is losing it entirely.
     *
     * Both reads follow the selected route, so on the backplane backend they
     * issue no BAR2 transaction and cannot abort; the sampler skips any slot
     * whose read returns FALSE. Hoisting them costs nothing and cannot make a
     * failing boot worse.
     */
    if (AppleBcmWifiLivenessPermitsBarAccess(liveness) ||
        TcmSelectedBackend(Context) ==
            (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
        /* What the CA7 is doing NOW, hoisted above the verdicts with the
         * other timeout diagnostics for the reason 0.58 hoisted them: the
         * reads that explain a timeout must not sit below the branches that
         * only a timeout takes. */
        AppleBcmWifiHwCaptureArmCoreState(Context,
                                          APPLE_BCM_WIFI_ARM_SLOT_AT_TIMEOUT);
        /* VSTATUS_READ is stamped INSIDE the reader, after the copy lands
         * (0.67.0.0) -- stamping it here said "the read was attempted" while
         * being read as "bytes landed", the caller-side variant of the
         * standing phantom. The reader has two silent early-returns, and a
         * record must not vouch for bytes it may not hold. */
        AppleBcmWifiReadVerificationStatus(Context, &layout);
        AppleBcmWifiHwSamplePostRelease(Context, TRUE);
    } else
        HW_LOG(DPFLTR_WARNING_LEVEL, "%s",
               "skipping the verification-area read-back: the function is "
               "not answering config space AND the direct BAR2 route is "
               "selected, so the read would abort. firmware_vstatus is "
               "UNREAD, not zero -- see post_release_sampled\n");

    /*
     * A function that never came back is a DIFFERENT failure from a firmware
     * that came up and published nothing, and the two used to be the same
     * 0xC0000185. Separate them here, before the generic timeout path.
     */
    Context->StartTelemetry.firmware_mailbox_signalled = 0u;

    if (attempt >= attempts &&
        liveness == (uint32_t)APPLE_BCM_WIFI_LIVENESS_TCM_UNBACKED) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "the endpoint is ALIVE and TARGET-ABORTING reads inside its "
               "own BAR2 (PCI Status Signaled Target Abort latched, "
               "cmd/status 0x%08lx, BAR2 base 0x%08lx). This is NOT a device "
               "that left the bus and NOT a chip reset -- the function is "
               "decoding and bus-mastering; one region of its SRAM stopped "
               "being backed after the signed CA7 release. Do not add a "
               "longer settle: nothing is coming back, because nothing "
               "left\n",
               (ULONG)Context->StartTelemetry.firmware_config_command_status,
               (ULONG)Context->StartTelemetry.firmware_config_bar2_base);
        AppleBcmWifiHwCaptureBackplaneDiagnostics(Context);
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_TCM_UNBACKED;
        status = STATUS_DEVICE_NOT_READY;
        goto cleanup;
    }

    /*
     * Backend-scoped like the gate itself: on the backplane backend a timeout
     * with no mailbox indication is NOT "no completion signal" -- the poll
     * read the word itself on every iteration, so the diagnosis is the
     * generic FIRMWARE_NOT_UP path below, which also dumps the firmware
     * console (a TCM read this backend has proven survivable).
     *
     * IT SAID THAT SINCE 0.52 AND THE CODE DID THE OPPOSITE. (0.58.0.0) The
     * condition tested `attempt >= attempts && boot_interrupt_observed == 0`
     * and nothing else -- no backend term at all. NO MSI HAS EVER BEEN
     * DELIVERED ON THIS PLATFORM, so boot_interrupt_observed is 0 on every
     * boot, which made this branch equivalent to `attempt >= attempts`: it
     * swallowed EVERY timeout, on every backend, and labelled it
     * NO_COMPLETION_SIGNAL.
     *
     * That is why 0.51 gen 68 reported signed_step 21 NO_COMPLETION_SIGNAL,
     * and why gens 97 and 98 never reached the generic path this comment
     * promises. Prose about the code is not the code; the backend term is
     * now actually present.
     */
    if (attempt >= attempts &&
        Context->StartTelemetry.firmware_boot_interrupt_observed == 0u &&
        TcmSelectedBackend(Context) !=
            (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "no boot MSI arrived within %lu ms of the signed CA7 release "
               "(claimed before/after %lu/%lu). TCM was not read after release; "
               "the firmware boot/interrupt handoff failed safely\n",
               APPLE_BCM_WIFI_FW_UP_TIMEOUT_MS,
               (ULONG)Context->StartTelemetry.firmware_boot_interrupts_before,
               (ULONG)Context->StartTelemetry.firmware_boot_interrupts_after);
        AppleBcmWifiHwCaptureBackplaneDiagnostics(Context);
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_NO_COMPLETION_SIGNAL;
        status = STATUS_DEVICE_NOT_READY;
        goto cleanup;
    }

    if (attempt >= attempts &&
        !AppleBcmWifiLivenessPermitsBarAccess(liveness)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "the Wi-Fi function never returned to the bus within %lu ms of "
               "the signed CA7 release (final liveness %lu). This is NOT "
               "\"firmware did not publish\" -- the endpoint itself is gone, "
               "which means the chip reset underneath us: either the signed "
               "bootloader rejected the image and reset, or the CA7 faulted "
               "into a watchdog. Read firmware_liveness, "
               "firmware_config_vendor_device and firmware_link_status; and "
               "note the Bluetooth function is fn1 of this SAME die, so if it "
               "died at the same moment the reset was chip-wide\n",
               APPLE_BCM_WIFI_FW_UP_TIMEOUT_MS, (ULONG)liveness);
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_DEVICE_OFF_BUS;
        status = STATUS_DEVICE_NOT_READY;
        goto cleanup;
    }

    if (attempt >= attempts) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "firmware did not publish a shared-info address within %lu ms "
               "(top-of-RAM word still reads the host's NVRAM token 0x%08lx). "
               "The image was copied, the %s trailer was placed, and the CA7 "
               "was released -- so read firmware_vstatus in start telemetry "
               "next: the host left it zeroed, so any non-zero word there is "
               "the bootloader's own verdict. All zero means the bootloader "
               "never reached the point of recording one. The firmware "
               "console below, if any, says more\n",
               APPLE_BCM_WIFI_FW_UP_TIMEOUT_MS, sharedAddress,
               layout.skip_reset_vector ? "SIGNED" : "unsigned");
        /*
         * The shared block is not available (that is the failure), so the
         * console descriptor cannot be located the normal way. Try anyway
         * from the LAST KNOWN shared address if a previous boot left one;
         * otherwise say so plainly rather than implying there was nothing to
         * print. brcmfmac is in the same position and calls
         * brcmf_pcie_bus_console_read(devinfo, true) unconditionally on this
         * path (pcie.c:1714).
         */
        if (AppleBcmWifiLivenessPermitsBarAccess(liveness))
            AppleBcmWifiDumpFirmwareConsole(Context);
        else
            HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
                   "  (no firmware console: the endpoint is off the bus)\n");
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_FIRMWARE_NOT_UP;
        status = STATUS_IO_DEVICE_ERROR;
        goto cleanup;
    }

    /*
     * The word changed, so the firmware is alive -- but the value must still
     * be inside the RAM window, not merely inside BAR2 (pcie.c:2124-2130).
     */
    if (sharedAddress < hw->RamBase ||
        sharedAddress >= hw->RamBase + hw->RamSize) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "firmware published shared-info address 0x%08lx, which is "
               "outside the RAM window [0x%08lx,0x%08lx). The firmware is "
               "running, so this is a RAM-window constant that does not match "
               "the image -- not a dead image\n",
               sharedAddress, hw->RamBase, hw->RamBase + hw->RamSize);
        Context->StartTelemetry.firmware_signed_step =
            (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_SHARED_ADDRESS_RANGE;
        status = STATUS_DEVICE_PROTOCOL_ERROR;
        goto cleanup;
    }

    hw->SharedAddress = sharedAddress;
    hw->FirmwareRunning = TRUE;
    Context->StartTelemetry.firmware_signed_step =
        (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_COMPLETE;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "firmware is running: shared-info at TCM+0x%08lx after %lu ms\n",
           sharedAddress, (attempt + 1) * 50u);
    status = STATUS_SUCCESS;

cleanup:
    /*
     * DISARM AND FINALIZE THE DOWNLOAD-WRITE RECEIPTS (0.72.0.0). Every
     * exit below the route decision passes through here, so the direct
     * write route cannot leak into steady state (host_cap, ring
     * descriptors keep their proven route), and the record always carries
     * how many bytes went out and how long the writes took -- for an
     * aborted download that is the partial copy, which is itself the
     * diagnosis.
     */
    if (hw->DownloadMeasureArmed) {
        if (hw->PerfFrequency != 0)
            Context->StartTelemetry.download_duration_ms = (uint32_t)(
                (hw->DownloadWriteTicks * 1000u) / hw->PerfFrequency);
        Context->StartTelemetry.download_bytes =
            hw->DownloadWriteBytes > 0xffffffffull
                ? 0xffffffffu
                : (uint32_t)hw->DownloadWriteBytes;
        HW_LOG(DPFLTR_INFO_LEVEL,
               "download writes: %lu bytes in %lu ms (%lu of them direct "
               "BAR2)\n",
               (ULONG)Context->StartTelemetry.download_bytes,
               (ULONG)Context->StartTelemetry.download_duration_ms,
               (ULONG)Context->StartTelemetry.download_direct_bytes);
        hw->DownloadMeasureArmed = FALSE;
    }
    hw->TcmDirectWriteArmed = FALSE;
    /* The hardware layer's own verdict on this stage -- see
     * start_disposition in AppleBcmWifiTelemetry.h. GET_VERSION refines it
     * later; a failure here is the record the devnode should end on. */
    Context->StartTelemetry.start_disposition =
        NT_SUCCESS(status) ? APPLE_BCM_WIFI_START_DISPOSITION_FIRMWARE_UP
                           : APPLE_BCM_WIFI_START_DISPOSITION_DOWNLOAD_FAILED;
    Context->StartTelemetry.start_disposition_status = (int32_t)status;
    if (trailer != NULL) {
        /* The trailer buffer holds the 0x100 random seed; do not leave it in
         * pool memory for the next allocator to inherit. */
        RtlSecureZeroMemory(trailer, trailerCapacity);
        ExFreePoolWithTag(trailer, APPLE_BCM_WIFI_POOL_TAG);
    }
    if (strippedNvram != NULL)
        ExFreePoolWithTag(strippedNvram, APPLE_BCM_WIFI_POOL_TAG);
    RtlSecureZeroMemory(seed, sizeof(seed));
    return status;
}

/* ==========================================================================
 * Stage 4: shared info
 * ========================================================================== */

NTSTATUS
AppleBcmWifiHwReadSharedInfo(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    UCHAR block[128];
    ULONG ringInfoAddress = 0;
    UCHAR ringInfoBlock[sizeof(APPLE_BCM_WIFI_RING_INFO)];

    if (!hw->FirmwareRunning)
        return STATUS_INVALID_DEVICE_STATE;
    if (!TcmCopyOut(Context, hw->SharedAddress, block, sizeof(block))) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "shared-info block at TCM+0x%08lx is outside BAR2\n",
               hw->SharedAddress);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * Decode each field at its own fixed byte offset rather than casting a
     * struct over the block: the project's standing rule is that a matching C
     * layout is not evidence. Offsets are cited in AppleBcmWifiHardware.h from
     * pcie.c:229-241.
     */
    if (!AppleBcmWifiParseSharedInfo(block, sizeof(block), hw->SharedAddress,
                                     hw->SharedAddress, &hw->Shared)) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "shared-info block failed validation (version outside 5..7, or "
               "an inconsistent flag/pointer set)\n");
        AppleBcmWifiDumpFirmwareConsole(Context);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    hw->MaxRxBufPost =
        (USHORT)(block[APPLE_BCM_WIFI_SHARED_MAX_RXBUFPOST_OFFSET] |
                 ((USHORT)block[APPLE_BCM_WIFI_SHARED_MAX_RXBUFPOST_OFFSET + 1]
                  << 8));
    if (hw->MaxRxBufPost == 0)
        hw->MaxRxBufPost = APPLE_BCM_WIFI_DEF_MAX_RXBUFPOST;
    /*
     * The FULL 32-bit rx_dataoffset (pcie.c:1814-1815); this used to decode
     * only the field's low half. The parser already read it le32.
     * Non-zero shifts every D2H ring-item decode, the event payload start
     * and the RX fallback (msgbuf.c:1404-1405, 1164-1165, 1210-1213); a
     * value at or beyond the smallest D2H item cannot be applied without
     * walking decodes off their items, so it is refused by name instead of
     * dereferenced.
     */
    hw->RxDataOffset = hw->Shared.ReceiveDataOffset;
    if (hw->RxDataOffset >= APPLE_BCM_WIFI_RX_DATAOFFSET_LIMIT) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "firmware published rx_dataoffset %lu, at or beyond the "
               "smallest D2H ring item (%u); refusing rather than decoding "
               "every completion at a wild offset\n",
               (ULONG)hw->RxDataOffset,
               APPLE_BCM_WIFI_RX_DATAOFFSET_LIMIT);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    ringInfoAddress = hw->Shared.RingInfoAddress;
    if (ringInfoAddress == 0 || ringInfoAddress >= Context->Bar2Length) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "ring-info address 0x%08lx is not inside BAR2 (0x%lx)\n",
               ringInfoAddress, Context->Bar2Length);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    if (!TcmCopyOut(Context, ringInfoAddress, ringInfoBlock,
                    sizeof(ringInfoBlock))) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s", "ring-info block is outside BAR2\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (!AppleBcmWifiParseRingInfo(ringInfoBlock, sizeof(ringInfoBlock), 0, 0,
                                   &hw->RingInfo)) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s", "ring-info block failed validation\n");
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    HW_LOG(DPFLTR_INFO_LEVEL,
           "shared info: version=%u flags=0x%08lx max_rxbufpost=%u "
           "rx_dataoffset=%u ring_info=0x%08lx\n",
           hw->Shared.Version, hw->Shared.Flags, hw->MaxRxBufPost,
           hw->RxDataOffset, ringInfoAddress);
    HW_LOG(DPFLTR_INFO_LEVEL,
           "ring info: mem=0x%08lx h2d_w=0x%08lx h2d_r=0x%08lx "
           "d2h_w=0x%08lx d2h_r=0x%08lx submit=%u complete=%u flow=%u\n",
           hw->RingInfo.RingMemoryAddress, hw->RingInfo.H2DWriteIndexAddress,
           hw->RingInfo.H2DReadIndexAddress, hw->RingInfo.D2HWriteIndexAddress,
           hw->RingInfo.D2HReadIndexAddress, hw->RingInfo.MaxSubmissionRings,
           hw->RingInfo.MaxCompletionRings, hw->RingInfo.MaxFlowRings);

    /*
     * HOST-MEMORY (DMA) RING INDICES ARE THE REFERENCE DEFAULT (0.71.0.0).
     * When the firmware advertises BRCMF_PCIE_SHARED_DMA_INDEX,
     * brcmf_pcie_init_share_ram_info() sets dma_idx_sz (2 with
     * SHARED_DMA_2B_IDX, else 4; pcie.c:1802-1807) and
     * brcmf_pcie_init_ringbuffers() then runs host-memory indices, taking
     * TCM only as the fallback when the coherent alloc fails
     * (pcie.c:1412-1430). 0.70 warned here and continued on TCM indices
     * unconditionally -- and the v47 record proved the consequence on every
     * start gen 209-216: flags 0x78010007 (bit16 SET, bit20 clear -> 4-byte
     * DMA indices), GET_VERSION submitted, doorbell rung, firmware consumed
     * NOTHING (h2d_ctl_dev_ridx 0 with the _OK receipt). The firmware was
     * reading its ring indices from host memory addresses this driver had
     * never programmed. The mode decision itself -- alloc, hostaddr
     * programming, fallback -- lives in AppleBcmWifiHwInitRings(), where
     * the reference makes it too.
     */
    if (hw->Shared.DmaIndexSize != 0) {
        HW_LOG(DPFLTR_INFO_LEVEL,
               "firmware advertises DMA ring indices (dma_idx_sz=%u); "
               "host-memory indices will be used, the reference default "
               "(pcie.c:1802-1807, 1412-1470)\n",
               hw->Shared.DmaIndexSize);
    }

    /*
     * Select the H2D doorbell and host-ready registers by the firmware's DAR
     * flag, not the core revision (0.68.0.0). brcmf_pcie_ring_mb_ring_bell()
     * (pcie.c:1211-1227) and brcmf_pcie_hostready() (pcie.c:1065-1073) test
     * shared.flags & BRCMF_PCIE_SHARED_DAR: set => 0xA20/0xA24, clear =>
     * 0x140/0x144. The rev-selected MailboxInt/Mask/IntMask stay as
     * AppleBcmWifiHwIdentify() chose them -- that part of the selection
     * matches brcmf_reginfo_64's actual scope. This runs before the first
     * doorbell: nothing rings H2DMailbox0/1 until AppleBcmWifiHwInitRings()
     * and AppleBcmWifiHwStartDatapath(), both downstream of here.
     */
    {
        BOOLEAN dar = (hw->Shared.Flags & APPLE_BCM_WIFI_SHARED_DAR) != 0;
        uint32_t selectState = APPLE_BCM_WIFI_MB_SELECT_SAMPLED;

        if (dar) {
            hw->Reg.H2DMailbox0 = APPLE_BCM_WIFI_PCIE2_64_H2D_MAILBOX_0;
            hw->Reg.H2DMailbox1 = APPLE_BCM_WIFI_PCIE2_64_H2D_MAILBOX_1;
            selectState |= APPLE_BCM_WIFI_MB_SELECT_DAR |
                           APPLE_BCM_WIFI_MB_SELECT_DAR_REGS;
        } else {
            hw->Reg.H2DMailbox0 = APPLE_BCM_WIFI_PCIE2_LEGACY_H2D_MAILBOX_0;
            hw->Reg.H2DMailbox1 = APPLE_BCM_WIFI_PCIE2_LEGACY_H2D_MAILBOX_1;
            selectState |= APPLE_BCM_WIFI_MB_SELECT_LEGACY_REGS;
        }
        /* The mailbox-data transport decision (pcie.c:1841-1843), recorded
         * where it is decided; AppleBcmWifiSendMailboxData() and the drain
         * switch consume it. */
        selectState |= hw->Shared.MailboxViaControlRing
                           ? APPLE_BCM_WIFI_MB_SELECT_VIA_CTL
                           : APPLE_BCM_WIFI_MB_SELECT_TCM_MAILBOX;
        Context->StartTelemetry.mailbox_select_state = selectState;
        Context->StartTelemetry.mailbox_h2d_mb0 = hw->Reg.H2DMailbox0;
        Context->StartTelemetry.mailbox_h2d_mb1 = hw->Reg.H2DMailbox1;
        HW_LOG(DPFLTR_INFO_LEVEL,
               "DAR flag %s -> H2D doorbell 0x%03lx / host-ready 0x%03lx; "
               "mailbox data via %s\n",
               dar ? "set" : "CLEAR", (ULONG)hw->Reg.H2DMailbox0,
               (ULONG)hw->Reg.H2DMailbox1,
               hw->Shared.MailboxViaControlRing ? "control ring (0x23/0x24)"
                                                : "TCM words + SBMBX");
    }

    /*
     * Tell the firmware about the host (0.68.0.0). For shared version >= 6,
     * brcmf_pcie_init_share_ram_info() writes host_cap/host_cap2 into the
     * shared block immediately after parsing it and before any ring is
     * initialised (pcie.c:1846-1861). This driver never did, so a v7
     * firmware read host_cap == 0 -- "the host speaks PCIEAPI version 0, no
     * DAR ack, no host-ready, deep sleep permitted" -- which is a legitimate
     * reason for it to consume nothing (audit W3-#1, the leading suspect for
     * gen 109). Same TCM write path as the scratch/ringupd words below.
     */
    if (hw->Shared.Version >= 6u) {
        uint32_t hostCap = hw->Shared.Version;

        if ((hw->Shared.Flags & APPLE_BCM_WIFI_SHARED_HOST_READY_DB1) != 0)
            hostCap |= APPLE_BCM_WIFI_HOSTCAP_H2D_ENABLE_HOSTRDY;
        if ((hw->Shared.Flags & APPLE_BCM_WIFI_SHARED_DAR) != 0)
            hostCap |= APPLE_BCM_WIFI_HOSTCAP_H2D_DAR;
        /* "Disable DS: this is not currently properly supported"
         * (pcie.c:1857-1858) -- always set. */
        hostCap |= APPLE_BCM_WIFI_HOSTCAP_DS_NO_OOB_DW;

        Context->StartTelemetry.host_cap_state =
            APPLE_BCM_WIFI_HOSTCAP_STATE_REACHED |
            APPLE_BCM_WIFI_HOSTCAP_STATE_VERSION_GE6;
        /*
         * The deep-sleep lever (0.70.0.0). This firmware ADVERTISES
         * INBAND_DS (shared flags bit30, BRCMF_PCIE_SHARED_INBAND_DS,
         * pcie.c:230; measured 0x78010007 gen 196) and the reference still
         * writes DS_NO_OOB_DW alone (pcie.c:1856), so parity is the
         * default. The knob exists to test the in-band deep-sleep contract
         * in one boot if the v47 record shows the firmware consuming
         * nothing; a forced bit is stamped FORCED so it can never read as
         * an organic measurement.
         */
        if (AppleBcmWifiHwReadParameterUlong(
                APPLE_BCM_WIFI_REG_HOST_CAP_DS_INBAND, 0u) != 0u) {
            hostCap |= APPLE_BCM_WIFI_HOSTCAP_DS_INBAND_DW;
            Context->StartTelemetry.host_cap_state |=
                APPLE_BCM_WIFI_HOSTCAP_STATE_DS_INBAND_FORCED;
            HW_LOG(DPFLTR_WARNING_LEVEL, "%s",
                   "host_cap DS_INBAND_DW FORCED by HostCapDsInbandDw; the "
                   "reference never sets it\n");
        }
        Context->StartTelemetry.host_cap_value = hostCap;
        if (!TcmWrite32(Context,
                        hw->SharedAddress +
                            APPLE_BCM_WIFI_SHARED_HOST_CAP_OFFSET,
                        hostCap)) {
            HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
                   "host_cap write into the shared block was refused\n");
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Context->StartTelemetry.host_cap_state |=
            APPLE_BCM_WIFI_HOSTCAP_STATE_WRITTEN;
        if (!TcmWrite32(Context,
                        hw->SharedAddress +
                            APPLE_BCM_WIFI_SHARED_HOST_CAP2_OFFSET,
                        0u)) {
            HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
                   "host_cap2 write into the shared block was refused\n");
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Context->StartTelemetry.host_cap_state |=
            APPLE_BCM_WIFI_HOSTCAP_STATE_CAP2_WRITTEN;
        HW_LOG(DPFLTR_INFO_LEVEL,
               "host_cap 0x%08lx / host_cap2 0 written at shared+%u/+%u "
               "(pcie.c:1846-1861)\n",
               (ULONG)hostCap, APPLE_BCM_WIFI_SHARED_HOST_CAP_OFFSET,
               APPLE_BCM_WIFI_SHARED_HOST_CAP2_OFFSET);
    } else {
        /* Version 5: the reference returns before the v6 features and never
         * writes host_cap (pcie.c:1834-1836). Recorded so "not written" is a
         * decision, not a gap. */
        Context->StartTelemetry.host_cap_state =
            APPLE_BCM_WIFI_HOSTCAP_STATE_REACHED |
            APPLE_BCM_WIFI_HOSTCAP_STATE_SKIPPED_VERSION;
    }
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Stage 5: rings
 * ========================================================================== */

/* Write one TCM ring-memory descriptor: max_items, item_size, and the 64-bit
 * device-visible base address. Offsets cited from pcie.c:243-247. */
static BOOLEAN
AppleBcmWifiWriteRingMem(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                         ULONG RingMemAddress, uint16_t MaxItems,
                         uint16_t ItemSize, uint64_t Iova)
{
    return TcmWrite16(Context,
                      RingMemAddress + APPLE_BCM_WIFI_RING_MAX_ITEM_OFFSET,
                      MaxItems) &&
           TcmWrite16(Context,
                      RingMemAddress + APPLE_BCM_WIFI_RING_LEN_ITEMS_OFFSET,
                      ItemSize) &&
           TcmWrite32(Context,
                      RingMemAddress +
                          APPLE_BCM_WIFI_RING_MEM_BASE_ADDR_OFFSET,
                      (ULONG)(Iova & 0xffffffffu)) &&
           TcmWrite32(Context,
                      RingMemAddress +
                          APPLE_BCM_WIFI_RING_MEM_BASE_ADDR_OFFSET + 4u,
                      (ULONG)(Iova >> 32));
}

/* Program one ringinfo hostaddr field: {low,high} words of a
 * msgbuf_buf_addr at RingInfoAddress + FieldOffset (pcie.c:1440-1466). */
static BOOLEAN
AppleBcmWifiWriteRingInfoHostAddr(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  ULONG RingInfoAddress, ULONG FieldOffset,
                                  uint64_t Iova)
{
    return TcmWrite32(Context, RingInfoAddress + FieldOffset,
                      (ULONG)(Iova & 0xffffffffu)) &&
           TcmWrite32(Context, RingInfoAddress + FieldOffset + 4u,
                      (ULONG)(Iova >> 32));
}

NTSTATUS
AppleBcmWifiHwInitRings(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    struct apple_bcm_wifi_ring_layout layout[APPLE_BCM_WIFI_COMMON_RING_COUNT];
    ULONG index;
    uint32_t dmaIdxState = 0;

    AppleBcmWifiGetCommonRingLayout(layout);

    /*
     * THE INDEX-MODE DECISION (0.71.0.0), made exactly where and how
     * brcmf_pcie_init_ringbuffers() makes it (pcie.c:1412-1470): if the
     * firmware advertised DMA indices (dma_idx_sz != 0, from
     * SHARED_DMA_INDEX/SHARED_DMA_2B_IDX at pcie.c:1802-1807), allocate ONE
     * host buffer for all four index arrays and program its addresses into
     * the ringinfo hostaddr fields; only an allocation failure drops the
     * mode back to TCM (pcie.c:1418-1419). This is the hardware-confirmed
     * GET_VERSION fix: v47 telemetry (gen 209-216) proved the firmware --
     * flags 0x78010007, bit16 SET -- consumed nothing from a control ring
     * whose indices lived in TCM, because it was fetching them from host
     * memory addresses that had never been programmed.
     *
     * The index buffer comes from the SAME DART arena as the scratch and
     * ring-update buffers below: same mapping, same cache attribute, same
     * barrier conventions (see the accessor block above TcmCopyIn).
     */
    hw->DmaIndexMode = FALSE;
    hw->DmaIndexSize = 0;
    hw->IndexBufferVirtual = NULL;
    hw->IndexBufferIova = 0;
    hw->IndexBufferSize = 0;
    RtlZeroMemory(&hw->DmaIndexLayout, sizeof(hw->DmaIndexLayout));
    if (hw->Shared.DmaIndexSize == 0) {
        /* Not advertised: TCM indices, as brcmf_pcie_read/write_tcm16
         * (pcie.c:1422-1430). Not a fallback -- the firmware's choice. */
        dmaIdxState = APPLE_BCM_WIFI_DMA_IDX_MODE_TCM;
    } else if (!AppleBcmWifiComputeDmaIndexLayout(
                   hw->RingInfo.MaxSubmissionRings,
                   hw->RingInfo.MaxCompletionRings, hw->Shared.DmaIndexSize,
                   &hw->DmaIndexLayout)) {
        /* Ring counts or index size no layout can be computed from. The
         * reference cannot hit this (its math is unconditional after the
         * flowring bound at pcie.c:1407-1410); falling back to TCM keeps
         * the failure shape identical to the alloc fallback and RECEIPTED
         * as its own cause. */
        dmaIdxState = APPLE_BCM_WIFI_DMA_IDX_MODE_TCM |
                      APPLE_BCM_WIFI_DMA_IDX_FALLBACK_GEOMETRY;
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "DMA-index layout refused (submit=%u complete=%u sz=%u); "
               "falling back to TCM indices\n",
               hw->RingInfo.MaxSubmissionRings,
               hw->RingInfo.MaxCompletionRings, hw->Shared.DmaIndexSize);
    } else {
        PVOID idxVirtual = NULL;
        uint64_t idxIova = 0;

        if (!AppleBcmDartArenaAlloc(&Context->Arena,
                                    hw->DmaIndexLayout.total_size,
                                    NTASI_DART_CLIENT_PAGE_SIZE, &idxVirtual,
                                    &idxIova)) {
            /* The reference's exact fallback: dma_idx_sz = 0, TCM indices
             * (pcie.c:1418-1430). */
            dmaIdxState = APPLE_BCM_WIFI_DMA_IDX_MODE_TCM |
                          APPLE_BCM_WIFI_DMA_IDX_FALLBACK_ALLOC;
            HW_LOG(DPFLTR_WARNING_LEVEL,
                   "arena exhausted allocating the %lu-byte DMA index "
                   "buffer; falling back to TCM indices (the reference's "
                   "alloc-failure path, pcie.c:1418-1419)\n",
                   (ULONG)hw->DmaIndexLayout.total_size);
        } else {
            /* memset(idxbuf, 0, bufsz) -- pcie.c:1432. */
            RtlZeroMemory(idxVirtual, hw->DmaIndexLayout.total_size);
            hw->IndexBufferVirtual = (PUCHAR)idxVirtual;
            hw->IndexBufferIova = idxIova;
            hw->IndexBufferSize = hw->DmaIndexLayout.total_size;
            hw->DmaIndexSize = hw->DmaIndexLayout.index_size;
            hw->DmaIndexMode = TRUE;
            dmaIdxState = APPLE_BCM_WIFI_DMA_IDX_MODE_DMA;

            /* PROGRAM THE RINGINFO HOSTADDR FIELDS (pcie.c:1440-1467):
             * each array's IOVA into its msgbuf_buf_addr slot. A refused
             * TCM write here is fatal, not a fallback -- a half-programmed
             * ringinfo would leave the firmware fetching indices from
             * addresses that are neither TCM nor this buffer. */
            if (!AppleBcmWifiWriteRingInfoHostAddr(
                    Context, hw->Shared.RingInfoAddress,
                    APPLE_BCM_WIFI_RINGINFO_H2D_W_HOSTADDR_OFFSET,
                    idxIova + hw->DmaIndexLayout.h2d_write_offset) ||
                !AppleBcmWifiWriteRingInfoHostAddr(
                    Context, hw->Shared.RingInfoAddress,
                    APPLE_BCM_WIFI_RINGINFO_H2D_R_HOSTADDR_OFFSET,
                    idxIova + hw->DmaIndexLayout.h2d_read_offset) ||
                !AppleBcmWifiWriteRingInfoHostAddr(
                    Context, hw->Shared.RingInfoAddress,
                    APPLE_BCM_WIFI_RINGINFO_D2H_W_HOSTADDR_OFFSET,
                    idxIova + hw->DmaIndexLayout.d2h_write_offset) ||
                !AppleBcmWifiWriteRingInfoHostAddr(
                    Context, hw->Shared.RingInfoAddress,
                    APPLE_BCM_WIFI_RINGINFO_D2H_R_HOSTADDR_OFFSET,
                    idxIova + hw->DmaIndexLayout.d2h_read_offset)) {
                Context->StartTelemetry.dma_idx_state = dmaIdxState;
                HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
                       "ringinfo hostaddr writes were refused; a partially "
                       "programmed ringinfo cannot be run on\n");
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            dmaIdxState |= APPLE_BCM_WIFI_DMA_IDX_HOSTADDR_PROGRAMMED;

            Context->StartTelemetry.dma_idx_h2d_w_iova_lo = (uint32_t)(
                (idxIova + hw->DmaIndexLayout.h2d_write_offset) & 0xffffffffu);
            Context->StartTelemetry.dma_idx_h2d_w_iova_hi = (uint32_t)(
                (idxIova + hw->DmaIndexLayout.h2d_write_offset) >> 32);
            Context->StartTelemetry.dma_idx_h2d_r_iova_lo = (uint32_t)(
                (idxIova + hw->DmaIndexLayout.h2d_read_offset) & 0xffffffffu);
            Context->StartTelemetry.dma_idx_h2d_r_iova_hi = (uint32_t)(
                (idxIova + hw->DmaIndexLayout.h2d_read_offset) >> 32);
            Context->StartTelemetry.dma_idx_d2h_w_iova_lo = (uint32_t)(
                (idxIova + hw->DmaIndexLayout.d2h_write_offset) & 0xffffffffu);
            Context->StartTelemetry.dma_idx_d2h_w_iova_hi = (uint32_t)(
                (idxIova + hw->DmaIndexLayout.d2h_write_offset) >> 32);
            Context->StartTelemetry.dma_idx_d2h_r_iova_lo = (uint32_t)(
                (idxIova + hw->DmaIndexLayout.d2h_read_offset) & 0xffffffffu);
            Context->StartTelemetry.dma_idx_d2h_r_iova_hi = (uint32_t)(
                (idxIova + hw->DmaIndexLayout.d2h_read_offset) >> 32);
            HW_LOG(DPFLTR_INFO_LEVEL,
                   "DMA (host-memory) ring indices: %lu bytes at iova "
                   "0x%llx, sz=%u, arrays h2d_w+0x%lx h2d_r+0x%lx "
                   "d2h_w+0x%lx d2h_r+0x%lx programmed into ringinfo "
                   "hostaddrs (pcie.c:1432-1470)\n",
                   (ULONG)hw->IndexBufferSize,
                   (unsigned long long)hw->IndexBufferIova,
                   hw->DmaIndexSize, (ULONG)hw->DmaIndexLayout.h2d_write_offset,
                   (ULONG)hw->DmaIndexLayout.h2d_read_offset,
                   (ULONG)hw->DmaIndexLayout.d2h_write_offset,
                   (ULONG)hw->DmaIndexLayout.d2h_read_offset);
        }
    }
    Context->StartTelemetry.dma_idx_state = dmaIdxState;
    Context->StartTelemetry.dma_idx_sz = hw->DmaIndexSize;

    /*
     * Index slot arithmetic, cited from brcmf_pcie_init_ringbuffers()
     * (pcie.c:1422-1430 and the per-ring loop that follows): with TCM
     * indices, each ring's write/read index is a 32-bit slot at
     * {h2d,d2h}_{w,r}_idx_ptr + ring_index * sizeof(u32); with DMA indices
     * the slot is a byte offset into the host index buffer at a dma_idx_sz
     * stride (idx_offset, pcie.c:1434). In both modes the H2D arrays index
     * submission rings and the D2H arrays completion rings, each numbered
     * from zero within its own class.
     */
    for (index = 0; index < APPLE_BCM_WIFI_COMMON_RING_COUNT; index++) {
        PAPPLE_BCM_WIFI_RING ring = &hw->CommonRings[index];
        uint16_t itemSize =
            AppleBcmWifiRingItemSize(&layout[index], hw->Shared.Version);
        SIZE_T bytes = (SIZE_T)layout[index].max_items * itemSize;
        PVOID virtualAddress = NULL;
        uint64_t iova = 0;
        ULONG ringMemAddress;
        BOOLEAN h2d = index < APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT;
        ULONG classIndex =
            h2d ? index : index - APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT;

        if (!AppleBcmDartArenaAlloc(&Context->Arena, bytes,
                                    NTASI_DART_CLIENT_PAGE_SIZE,
                                    &virtualAddress, &iova)) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "arena exhausted allocating ring %lu (%Iu bytes)\n", index,
                   bytes);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(virtualAddress, bytes);

        ring->Virtual = (PUCHAR)virtualAddress;
        ring->Iova = iova;
        ring->Id = (uint16_t)index;
        ring->HostToDevice = h2d;
        AppleBcmWifiRingStateInit(&ring->State, layout[index].max_items,
                                  itemSize);

        if (hw->DmaIndexMode) {
            ring->WriteIndexSlot =
                (h2d ? hw->DmaIndexLayout.h2d_write_offset
                     : hw->DmaIndexLayout.d2h_write_offset) +
                classIndex * (ULONG)hw->DmaIndexSize;
            ring->ReadIndexSlot = (h2d ? hw->DmaIndexLayout.h2d_read_offset
                                       : hw->DmaIndexLayout.d2h_read_offset) +
                                  classIndex * (ULONG)hw->DmaIndexSize;
        } else {
            ring->WriteIndexSlot =
                (h2d ? hw->RingInfo.H2DWriteIndexAddress
                     : hw->RingInfo.D2HWriteIndexAddress) +
                classIndex * (ULONG)sizeof(uint32_t);
            ring->ReadIndexSlot = (h2d ? hw->RingInfo.H2DReadIndexAddress
                                       : hw->RingInfo.D2HReadIndexAddress) +
                                  classIndex * (ULONG)sizeof(uint32_t);
        }

        ringMemAddress = hw->RingInfo.RingMemoryAddress +
                         index * APPLE_BCM_WIFI_RING_MEM_SZ;
        if (!AppleBcmWifiWriteRingMem(Context, ringMemAddress,
                                      layout[index].max_items, itemSize,
                                      iova)) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "ring %lu memory descriptor at TCM+0x%08lx is outside "
                   "BAR2\n",
                   index, ringMemAddress);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        /* Both indices start at zero on a freshly-booted firmware. In DMA
         * mode this lands in the already-zeroed host buffer (the memset of
         * pcie.c:1432); in TCM mode it is the same TCM write as ever. */
        if (!AppleBcmWifiRingIndexWrite16(Context, ring->WriteIndexSlot, 0) ||
            !AppleBcmWifiRingIndexWrite16(Context, ring->ReadIndexSlot, 0)) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "ring %lu index slots are outside the %s\n", index,
                   hw->DmaIndexMode ? "index buffer" : "BAR2 window");
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        ring->Live = TRUE;

        HW_LOG(DPFLTR_INFO_LEVEL,
               "ring %lu: %u x %u bytes at iova 0x%llx, w_idx %s+0x%08lx "
               "r_idx %s+0x%08lx\n",
               index, layout[index].max_items, itemSize,
               (unsigned long long)iova, hw->DmaIndexMode ? "idxbuf" : "TCM",
               ring->WriteIndexSlot, hw->DmaIndexMode ? "idxbuf" : "TCM",
               ring->ReadIndexSlot);
    }

    /*
     * The D2H scratch and ring-update buffers. brcmfmac allocates
     * BRCMF_DMA_D2H_SCRATCH_BUF_LEN (8) and BRCMF_DMA_D2H_RINGUPD_BUF_LEN
     * (1024) and publishes address+length into the shared block at
     * BRCMF_SHARED_DMA_SCRATCH_{ADDR,LEN}_OFFSET and
     * BRCMF_SHARED_DMA_RINGUPD_{ADDR,LEN}_OFFSET (pcie.c:256-268 for the
     * offsets, and brcmf_pcie_init_scratchbuffers for the writes).
     */
    {
        PVOID scratch = NULL;
        PVOID ringUpd = NULL;
        uint64_t scratchIova = 0;
        uint64_t ringUpdIova = 0;

        if (!AppleBcmDartArenaAlloc(&Context->Arena,
                                    APPLE_BCM_WIFI_DMA_D2H_SCRATCH_BUF_LEN,
                                    NTASI_DART_CLIENT_PAGE_SIZE, &scratch,
                                    &scratchIova) ||
            !AppleBcmDartArenaAlloc(&Context->Arena,
                                    APPLE_BCM_WIFI_DMA_D2H_RINGUPD_BUF_LEN,
                                    NTASI_DART_CLIENT_PAGE_SIZE, &ringUpd,
                                    &ringUpdIova)) {
            HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
                   "arena exhausted allocating the scratch/ring-update "
                   "buffers\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        hw->ScratchVirtual = (PUCHAR)scratch;
        hw->ScratchIova = scratchIova;
        hw->RingUpdVirtual = (PUCHAR)ringUpd;
        hw->RingUpdIova = ringUpdIova;

        if (!TcmWrite32(Context,
                        hw->SharedAddress +
                            APPLE_BCM_WIFI_SHARED_DMA_SCRATCH_ADDR_OFFSET,
                        (ULONG)(scratchIova & 0xffffffffu)) ||
            !TcmWrite32(Context,
                        hw->SharedAddress +
                            APPLE_BCM_WIFI_SHARED_DMA_SCRATCH_ADDR_OFFSET + 4u,
                        (ULONG)(scratchIova >> 32)) ||
            !TcmWrite32(Context,
                        hw->SharedAddress +
                            APPLE_BCM_WIFI_SHARED_DMA_SCRATCH_LEN_OFFSET,
                        APPLE_BCM_WIFI_DMA_D2H_SCRATCH_BUF_LEN) ||
            !TcmWrite32(Context,
                        hw->SharedAddress +
                            APPLE_BCM_WIFI_SHARED_DMA_RINGUPD_ADDR_OFFSET,
                        (ULONG)(ringUpdIova & 0xffffffffu)) ||
            !TcmWrite32(Context,
                        hw->SharedAddress +
                            APPLE_BCM_WIFI_SHARED_DMA_RINGUPD_ADDR_OFFSET + 4u,
                        (ULONG)(ringUpdIova >> 32)) ||
            !TcmWrite32(Context,
                        hw->SharedAddress +
                            APPLE_BCM_WIFI_SHARED_DMA_RINGUPD_LEN_OFFSET,
                        APPLE_BCM_WIFI_DMA_D2H_RINGUPD_BUF_LEN)) {
            HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
                   "scratch/ring-update shared-block writes are outside "
                   "BAR2\n");
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }

    /* IOCTL request buffer, IOCTL-response pool, RX, TX and event pools.
     * The response pool is DISTINCT from the request buffer, mirroring the
     * reference's ioctbuf (msgbuf.c:1727-1732) vs the posted ioctlresp
     * buffers (msgbuf.c:1049-1128) -- see the pool comment in
     * AppleBcmWifiHardware.h. */
    {
        PVOID ioctlBuffer = NULL;
        PVOID ioctlRespPool = NULL;
        PVOID rxPool = NULL;
        PVOID txPool = NULL;
        PVOID eventPool = NULL;

        if (!AppleBcmDartArenaAlloc(&Context->Arena,
                                    APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE,
                                    NTASI_DART_CLIENT_PAGE_SIZE, &ioctlBuffer,
                                    &hw->IoctlIova) ||
            !AppleBcmDartArenaAlloc(
                &Context->Arena,
                (SIZE_T)APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE *
                    APPLE_BCM_WIFI_IOCTLRESP_BUFFER_COUNT,
                NTASI_DART_CLIENT_PAGE_SIZE, &ioctlRespPool,
                &hw->IoctlRespPoolIova) ||
            !AppleBcmDartArenaAlloc(
                &Context->Arena,
                (SIZE_T)APPLE_BCM_WIFI_RX_BUFFER_SIZE *
                    APPLE_BCM_WIFI_RX_BUFFER_COUNT,
                NTASI_DART_CLIENT_PAGE_SIZE, &rxPool, &hw->RxPoolIova) ||
            !AppleBcmDartArenaAlloc(
                &Context->Arena,
                (SIZE_T)APPLE_BCM_WIFI_TX_BUFFER_SIZE *
                    APPLE_BCM_WIFI_TX_BUFFER_COUNT,
                NTASI_DART_CLIENT_PAGE_SIZE, &txPool, &hw->TxPoolIova) ||
            !AppleBcmDartArenaAlloc(
                &Context->Arena,
                (SIZE_T)APPLE_BCM_WIFI_EVENT_BUFFER_SIZE *
                    APPLE_BCM_WIFI_EVENT_BUFFER_COUNT,
                NTASI_DART_CLIENT_PAGE_SIZE, &eventPool,
                &hw->EventPoolIova)) {
            HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
                   "arena exhausted allocating the IOCTL/RX/TX/event pools\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        hw->IoctlVirtual = (PUCHAR)ioctlBuffer;
        hw->IoctlRespPoolVirtual = (PUCHAR)ioctlRespPool;
        hw->IoctlRespLastBufferId = APPLE_BCM_WIFI_IOCTLRESP_BUFFER_COUNT;
        hw->RxPoolVirtual = (PUCHAR)rxPool;
        hw->TxPoolVirtual = (PUCHAR)txPool;
        hw->EventPoolVirtual = (PUCHAR)eventPool;
    }

    hw->RingsLive = TRUE;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "all five common rings published; arena used 0x%Ix of 0x%llx "
           "bytes\n",
           Context->Arena.Offset, (unsigned long long)Context->Arena.Length);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Ring submit / complete
 * ========================================================================== */

/* Refresh a ring's cached device index from its index slot (TCM or the
 * host DMA index buffer, per hw->DmaIndexMode). */
static VOID
AppleBcmWifiRingSyncFromDevice(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               PAPPLE_BCM_WIFI_RING Ring)
{
    USHORT value = 0;

    if (Ring->HostToDevice) {
        /* For a submission ring the device owns the read index. */
        if (AppleBcmWifiRingIndexRead16(Context, Ring->ReadIndexSlot, &value))
            AppleBcmWifiRingObserveReadIndex(&Ring->State, value);
    } else {
        /* For a completion ring the device owns the write index. */
        if (AppleBcmWifiRingIndexRead16(Context, Ring->WriteIndexSlot, &value))
            AppleBcmWifiRingObserveWriteIndex(&Ring->State, value);
    }
}

/*
 * MSGBUF INSTRUMENTATION (0.53.0.0), READ-ONLY.
 *
 * Read one ring's pair of indices straight back out of the published index
 * slots and pack them into one word: low half the HOST-owned index, high
 * half the DEVICE-owned one. On a submission ring the host owns the write
 * index and the device owns the read index; on a completion ring it is the
 * other way round.
 *
 * Reading back from the slot is the whole point. Reporting Ring->State would
 * prove only that this driver incremented one of its own variables -- the
 * exact class of phantom that has cost this project seven separate rounds. A
 * value that came back out of device-visible memory (TCM, or in DMA-index
 * mode the host buffer the firmware DMAs) proves the index got there.
 *
 * Each half sets its receipt bit ONLY if its slot read returned TRUE, so a
 * refused window move (or an out-of-bounds DMA slot) leaves the half at zero
 * WITH the bit clear and can never be read as a genuine index of zero. A
 * ring that is not live is not sampled at all: its slots are not yet
 * meaningful.
 */
/*
 * msgbuf_sampled is written from the DPC sweep (DISPATCH_LEVEL) as well as
 * from the PASSIVE submit and poll paths, so a plain |= could drop a receipt
 * bit to a preempting DPC. A receipt that can silently go missing is worse
 * than no receipt at all -- it turns "I was not taken" back into a guess.
 */
static VOID
AppleBcmWifiMsgbufReceipt(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                          uint32_t Bits)
{
    (VOID)InterlockedOr(
        (volatile LONG *)&Context->StartTelemetry.msgbuf_sampled, (LONG)Bits);
}

static uint32_t
AppleBcmWifiSampleRingIndices(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                              const APPLE_BCM_WIFI_RING *Ring,
                              uint32_t HostOkBit, uint32_t DeviceOkBit)
{
    USHORT hostIndex = 0;
    USHORT deviceIndex = 0;
    ULONG hostSlot;
    ULONG deviceSlot;

    if (!Ring->Live)
        return 0;
    if (Ring->HostToDevice) {
        hostSlot = Ring->WriteIndexSlot;
        deviceSlot = Ring->ReadIndexSlot;
    } else {
        hostSlot = Ring->ReadIndexSlot;
        deviceSlot = Ring->WriteIndexSlot;
    }
    if (AppleBcmWifiRingIndexRead16(Context, hostSlot, &hostIndex))
        AppleBcmWifiMsgbufReceipt(Context, HostOkBit);
    if (AppleBcmWifiRingIndexRead16(Context, deviceSlot, &deviceIndex))
        AppleBcmWifiMsgbufReceipt(Context, DeviceOkBit);
    return ((uint32_t)deviceIndex << 16) | (uint32_t)hostIndex;
}

/*
 * Sample both control rings -- the pair GET_VERSION actually travels on -- and
 * write them into the two words the caller nominates. Pure reads.
 */
static VOID
AppleBcmWifiSampleControlRings(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               uint32_t *H2DOut, uint32_t *D2HOut,
                               uint32_t H2DHostBit, uint32_t H2DDeviceBit,
                               uint32_t D2HHostBit, uint32_t D2HDeviceBit)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;

    *H2DOut = AppleBcmWifiSampleRingIndices(
        Context, &hw->CommonRings[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT],
        H2DHostBit, H2DDeviceBit);
    *D2HOut = AppleBcmWifiSampleRingIndices(
        Context, &hw->CommonRings[APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE],
        D2HHostBit, D2HDeviceBit);
}

/* dma_idx_state receipts. Interlocked for the same reason msgbuf_sampled is:
 * a receipt that can be lost to a preempting writer is worse than none. */
static VOID
AppleBcmWifiDmaIdxReceipt(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                          uint32_t Bits)
{
    (VOID)InterlockedOr(
        (volatile LONG *)&Context->StartTelemetry.dma_idx_state, (LONG)Bits);
}

/*
 * v48: sample the three control-ring index slots the DMA-index fix hinges on
 * -- the H2D write index this host published, the D2H read index this host
 * published, and the D2H write index only the DEVICE can move -- into three
 * nominated fields. Read through the SAME accessor the datapath uses, so the
 * record shows what the firmware could see in whichever mode this boot ran,
 * with one receipt bit per successful read (companion-bit rule) plus the
 * caller's SAMPLED bit. Pure reads at PASSIVE (submit/timeout paths only).
 */
static VOID
AppleBcmWifiSampleDmaIndexTriple(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                 uint32_t *H2DWidxOut, uint32_t *D2HRidxOut,
                                 uint32_t *D2HWidxOut, uint32_t SampledBit,
                                 uint32_t H2DWOkBit, uint32_t D2HROkBit,
                                 uint32_t D2HWOkBit)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    PAPPLE_BCM_WIFI_RING h2dCtl =
        &hw->CommonRings[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT];
    PAPPLE_BCM_WIFI_RING d2hCtl =
        &hw->CommonRings[APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE];
    USHORT value;

    AppleBcmWifiDmaIdxReceipt(Context, SampledBit);
    value = 0;
    if (h2dCtl->Live &&
        AppleBcmWifiRingIndexRead16(Context, h2dCtl->WriteIndexSlot, &value)) {
        *H2DWidxOut = (uint32_t)value;
        AppleBcmWifiDmaIdxReceipt(Context, H2DWOkBit);
    }
    value = 0;
    if (d2hCtl->Live &&
        AppleBcmWifiRingIndexRead16(Context, d2hCtl->ReadIndexSlot, &value)) {
        *D2HRidxOut = (uint32_t)value;
        AppleBcmWifiDmaIdxReceipt(Context, D2HROkBit);
    }
    value = 0;
    if (d2hCtl->Live &&
        AppleBcmWifiRingIndexRead16(Context, d2hCtl->WriteIndexSlot, &value)) {
        *D2HWidxOut = (uint32_t)value;
        AppleBcmWifiDmaIdxReceipt(Context, D2HWOkBit);
    }
}

/* Ring the H2D doorbell for a submission ring, after publishing the write
 * index. brcmf_pcie_ring_mb_ring_bell() writes h2d_mailbox_0 (pcie.c).
 *
 * The address and the value are RECORDED here rather than left to be
 * re-derived from Reg.H2DMailbox0 by whoever reads the telemetry, because
 * "which register did the doorbell actually go to" is one of the two things
 * the stage-13 timeout cannot currently answer. */
static VOID
AppleBcmWifiRingDoorbell(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    const ULONG doorbellAddress = hw->Reg.H2DMailbox0;
    const ULONG doorbellValue = 1u;

    /*
     * STAMPED BEFORE THE WRITE, ON PURPOSE. The address and value must
     * survive a write that never returns -- otherwise the one case where they
     * matter most is the one case they are missing. DOORBELL_ARMED therefore
     * means ATTEMPTED, and DOORBELL_RETURNED below means the MMIO write came
     * back. attempts > completions is an MMIO write that did not return.
     */
    Context->StartTelemetry.doorbell_address = (uint32_t)doorbellAddress;
    Context->StartTelemetry.doorbell_value = (uint32_t)doorbellValue;
    AppleBcmWifiMsgbufReceipt(Context, APPLE_BCM_WIFI_MSGBUF_DOORBELL_ARMED);
    (VOID)InterlockedIncrement(&hw->DoorbellAttempts);

    Pcie2Write32(Context, doorbellAddress, doorbellValue);

    (VOID)InterlockedIncrement(&hw->DoorbellCompletions);
    (VOID)InterlockedIncrement(&hw->DoorbellWrites);
    AppleBcmWifiMsgbufReceipt(Context, APPLE_BCM_WIFI_MSGBUF_DOORBELL_RETURNED);
}

/*
 * Reserve one slot on a submission ring, copy the caller's message in, publish
 * the write index to TCM, and ring the doorbell. Returns FALSE when the ring
 * is full -- callers must treat that as backpressure, never as a reason to
 * overwrite an unread slot.
 */
/* The critical section RingSubmit guards, shared by both lock shapes below.
 * Must be entered with the submit serialisation held. */
static BOOLEAN
AppleBcmWifiRingSubmitLocked(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                             PAPPLE_BCM_WIFI_RING Ring, const void *Message,
                             ULONG MessageLength, BOOLEAN RingDoorbell)
{
    uint16_t slot = 0;
    PUCHAR destination;
    BOOLEAN firstDoorbell = FALSE;

    if (!Ring->Live || Ring->Virtual == NULL)
        return FALSE;

    AppleBcmWifiRingSyncFromDevice(Context, Ring);
    if (!AppleBcmWifiRingReserveForWrite(&Ring->State, &slot))
        return FALSE;

    destination = Ring->Virtual + (SIZE_T)slot * Ring->State.item_len;
    RtlZeroMemory(destination, Ring->State.item_len);
    RtlCopyMemory(destination, Message, MessageLength);

    /* The descriptor must be visible before the index that publishes it. */
    AppleBcmDartArenaWriteBarrier();
    (VOID)AppleBcmWifiRingIndexWrite16(Context, Ring->WriteIndexSlot,
                                       Ring->State.write_index);
    AppleBcmDartArenaWriteBarrier();

    /*
     * MSGBUF INSTRUMENTATION (0.53.0.0). Reads only; no ring state is
     * touched and no behaviour changes. See the version-34 block in
     * AppleBcmWifiTelemetry.h for why each sample is taken where it is.
     *
     * The _before pair is LATCHED ONCE, at the first doorbell -- the msgbuf
     * layer's first device-visible action -- so it stays a true baseline
     * however many submits follow. The _after pair is refreshed on every
     * doorbell and therefore ends up describing the last one.
     */
    AppleBcmWifiMsgbufReceipt(Context,
                              APPLE_BCM_WIFI_MSGBUF_SUBMIT_SITE_REACHED);
    (VOID)InterlockedIncrement(&Context->Hardware.SubmitSiteEntries);

    /*
     * ONLY THE CONTROL RING IS SAMPLED (0.54.0.0).
     *
     * 0.53 sampled on every doorbell. Every RX-buffer post rings the same
     * doorbell, and there are up to 256 of them, so that added roughly a
     * thousand config-space window moves to AppleBcmWifiHwStartDatapath() --
     * inside the exact region gen 93 stopped in, and absent from 0.52 which
     * got further. Instrumentation that changes the cost of the path it
     * measures is not instrumentation.
     *
     * Nothing is lost: every index this block exists to discriminate lives on
     * the control ring, which is what GET_VERSION travels on. The skip is
     * receipted so it can never look like a sample that returned zeros.
     */
    if (Ring->Id != (uint16_t)APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT) {
        AppleBcmWifiMsgbufReceipt(
            Context, APPLE_BCM_WIFI_MSGBUF_SAMPLE_SKIPPED_NON_CONTROL);
        if (RingDoorbell)
            AppleBcmWifiRingDoorbell(Context);
        return TRUE;
    }

    if ((Context->StartTelemetry.msgbuf_sampled &
         APPLE_BCM_WIFI_MSGBUF_BEFORE_LATCHED) == 0u) {
        AppleBcmWifiSampleControlRings(
            Context, &Context->StartTelemetry.h2d_write_index_before,
            &Context->StartTelemetry.d2h_read_index_before,
            APPLE_BCM_WIFI_MSGBUF_H2D_BEFORE_HOST_OK,
            APPLE_BCM_WIFI_MSGBUF_H2D_BEFORE_DEV_OK,
            APPLE_BCM_WIFI_MSGBUF_D2H_BEFORE_HOST_OK,
            APPLE_BCM_WIFI_MSGBUF_D2H_BEFORE_DEV_OK);
        AppleBcmWifiMsgbufReceipt(Context,
                                  APPLE_BCM_WIFI_MSGBUF_BEFORE_LATCHED);
        /*
         * Stamp and FLUSH before the first doorbell, because that write is
         * the first thing this layer does that the device can see, and every
         * previous round that let a device-visible action run ahead of the
         * record lost the boot that followed.
         *
         * This goes through the ordinary publish, which enforces its own IRQL
         * gate and counts a refusal in publish_irql_refusals. On the
         * backplane route -- the shipping one -- the submit critical section
         * is a KMUTEX at PASSIVE_LEVEL, so the flush lands; on the direct
         * spinlock route it would be refused and counted rather than
         * bugchecking. Either way the FIRST_DOORBELL_FLUSHED bit below says
         * only that the attempt was made, and publish_irql_refusals says
         * whether it took.
         */
        AppleBcmWifiMsgbufReceipt(
            Context, APPLE_BCM_WIFI_MSGBUF_FIRST_DOORBELL_FLUSHED);
        AppleBcmWifiHwPublishTelemetryAtSite(
            Context, APPLE_BCM_WIFI_PUBLISH_SITE_PRE_FIRST_DOORBELL, TRUE);
        /*
         * SET AFTER THE PUBLISH RETURNS, so it can only ever appear in a
         * LATER record. If the pre-doorbell record is the last one and this
         * bit is clear everywhere, the flush itself -- ZwFlushKey, synchronous
         * hive I/O inside a PnP start callback -- is where execution stopped.
         * That is a different fault from the doorbell, and gen 93 had no way
         * to tell them apart.
         */
        AppleBcmWifiMsgbufReceipt(
            Context, APPLE_BCM_WIFI_MSGBUF_FIRST_FLUSH_RETURNED);
        firstDoorbell = TRUE;
    }

    /*
     * v47: the CONTROL ring's own doorbell register+value, stamped only on
     * this (control-only) tail. doorbell_address/doorbell_value (v34) are
     * overwritten by EVERY ring's doorbell -- 256 RX posts ring the same
     * bell -- so at read time they describe the LAST doorbell, not
     * necessarily the one GET_VERSION depended on. All submit rings share
     * H2DMailbox0 (brcmf_pcie_ring_mb_ring_bell, pcie.c:1211-1227, value 1,
     * DAR-selected register), so the pairs are expected to match; recording
     * the control one separately makes that an observation, not an
     * inference.
     */
    Context->StartTelemetry.ctl_doorbell_address =
        (uint32_t)Context->Hardware.Reg.H2DMailbox0;
    Context->StartTelemetry.ctl_doorbell_value = 1u;

    AppleBcmWifiRingDoorbell(Context);

    AppleBcmWifiSampleControlRings(
        Context, &Context->StartTelemetry.h2d_write_index_after,
        &Context->StartTelemetry.d2h_read_index_after,
        APPLE_BCM_WIFI_MSGBUF_H2D_AFTER_HOST_OK,
        APPLE_BCM_WIFI_MSGBUF_H2D_AFTER_DEV_OK,
        APPLE_BCM_WIFI_MSGBUF_D2H_AFTER_HOST_OK,
        APPLE_BCM_WIFI_MSGBUF_D2H_AFTER_DEV_OK);

    /*
     * THE SECOND HALF OF THE BRACKET. Without this the pre-doorbell flush is
     * the last word, and a record from it is silent about everything the
     * doorbell did -- which is precisely how gen 93 was misread. With both,
     * the site tells you which side of the doorbell execution reached:
     *
     *   PRE_FIRST_DOORBELL   stopped at or before the doorbell write
     *   POST_FIRST_DOORBELL  the doorbell completed; the fault is later
     */
    if (firstDoorbell) {
        AppleBcmWifiMsgbufReceipt(
            Context, APPLE_BCM_WIFI_MSGBUF_POST_DOORBELL_FLUSHED);
        AppleBcmWifiHwPublishTelemetryAtSite(
            Context, APPLE_BCM_WIFI_PUBLISH_SITE_POST_FIRST_DOORBELL, TRUE);
    }
    return TRUE;
}

static BOOLEAN
AppleBcmWifiRingSubmitEx(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                         PAPPLE_BCM_WIFI_RING Ring, const void *Message,
                         ULONG MessageLength, BOOLEAN RingDoorbell)
{
    BOOLEAN submitted;
    KIRQL oldIrql;

    if (!Ring->Live || Ring->Virtual == NULL)
        return FALSE;
    if (MessageLength > Ring->State.item_len)
        return FALSE;

    if (TcmSelectedBackend(Context) ==
            (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE &&
        !(Context->Hardware.DmaIndexMode &&
          Context->Hardware.FixedPcie2Verified)) {
        /*
         * THE BACKPLANE BACKEND'S LOCK SHAPE (non-DMA-index / unverified-fixed
         * fallback). Publishing the write index via config-space window moves
         * is PASSIVE_LEVEL only, so guard with SubmitMutex and reject DISPATCH
         * submits. When BOTH DmaIndexMode and FixedPcie2Verified are active,
         * indices live in coherent host DMA memory and doorbells hit the fixed
         * BAR0+0x2000 PCIe2 aperture, so the DISPATCH-safe spinlock path below
         * is used for DPC event/RX buffer reposts and TX frames.
         */
        if (KeGetCurrentIrql() > PASSIVE_LEVEL)
            return FALSE;
        KeWaitForSingleObject(&Context->Hardware.SubmitMutex, Executive,
                              KernelMode, FALSE, NULL);
        submitted = AppleBcmWifiRingSubmitLocked(Context, Ring, Message,
                                                 MessageLength, RingDoorbell);
        KeReleaseMutex(&Context->Hardware.SubmitMutex, FALSE);
        return submitted;
    }

    /*
     * Reserve, fill and publish under one lock -- see the note on
     * APPLE_BCM_WIFI_HARDWARE::SubmitLock. Callable at PASSIVE_LEVEL (the
     * IOCTL path) and DISPATCH_LEVEL (the DPC's buffer reposts and the TX
     * queue), never from the ISR, so KeAcquireSpinLock is the right
     * primitive.
     */
    KeAcquireSpinLock(&Context->Hardware.SubmitLock, &oldIrql);
    submitted = AppleBcmWifiRingSubmitLocked(Context, Ring, Message,
                                             MessageLength, RingDoorbell);
    KeReleaseSpinLock(&Context->Hardware.SubmitLock, oldIrql);
    return submitted;
}

static BOOLEAN
AppleBcmWifiRingSubmit(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                       PAPPLE_BCM_WIFI_RING Ring, const void *Message,
                       ULONG MessageLength)
{
    return AppleBcmWifiRingSubmitEx(Context, Ring, Message, MessageLength,
                                    TRUE);
}

static VOID
AppleBcmWifiSetRingLive(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                        PAPPLE_BCM_WIFI_RING Ring, BOOLEAN Live)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    KIRQL oldIrql;

    if (TcmSelectedBackend(Context) ==
            (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE &&
        !(hw->DmaIndexMode && hw->FixedPcie2Verified)) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            KeWaitForSingleObject(&hw->SubmitMutex, Executive, KernelMode,
                                  FALSE, NULL);
            Ring->Live = Live;
            KeReleaseMutex(&hw->SubmitMutex, FALSE);
        } else {
            Ring->Live = Live;
        }
        return;
    }

    KeAcquireSpinLock(&hw->SubmitLock, &oldIrql);
    Ring->Live = Live;
    KeReleaseSpinLock(&hw->SubmitLock, oldIrql);
}

VOID
AppleBcmWifiHwRingDoorbell(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    if (Context != NULL && Context->Hardware.FirmwareRunning)
        AppleBcmWifiRingDoorbell(Context);
}

/* Post one RX buffer onto the RXPOST submission ring (with optional doorbell). */
static BOOLEAN
AppleBcmWifiPostRxBufferEx(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, ULONG Index,
                           BOOLEAN RingDoorbell)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    APPLE_BCM_WIFI_RX_BUFFER_POST post;
    uint64_t iova = hw->RxPoolIova +
                    (uint64_t)Index * APPLE_BCM_WIFI_RX_BUFFER_SIZE;

    RtlZeroMemory(&post, sizeof(post));
    post.Header.Type = APPLE_BCM_WIFI_MSG_RX_BUFFER_POST;
    post.Header.InterfaceIndex = 0;
    post.Header.RequestId = Index;
    post.DataBufferLength = APPLE_BCM_WIFI_RX_BUFFER_SIZE;
    post.DataBufferAddress.Low = (uint32_t)(iova & 0xffffffffu);
    post.DataBufferAddress.High = (uint32_t)(iova >> 32);

    return AppleBcmWifiRingSubmitEx(
        Context, &hw->CommonRings[APPLE_BCM_WIFI_RING_H2D_RXPOST_SUBMIT],
        &post, sizeof(post), RingDoorbell);
}

/* Post one IOCTL-response or event buffer onto the control submission ring. */
static BOOLEAN
AppleBcmWifiPostControlBuffer(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                              uint8_t MessageType, uint32_t RequestId,
                              uint64_t Iova, uint16_t Length)
{
    APPLE_BCM_WIFI_RESPONSE_BUFFER_POST post;

    AppleBcmWifiBuildResponseBufferPost(&post, MessageType, RequestId, Iova,
                                        Length);
    return AppleBcmWifiRingSubmit(
        Context,
        &Context->Hardware.CommonRings[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT],
        &post, sizeof(post));
}

/* ==========================================================================
 * Completion processing
 * ========================================================================== */

static VOID
AppleBcmWifiHandleIoctlCompletion(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  const UCHAR *Item)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    const APPLE_BCM_WIFI_IOCTL_COMPLETION *completion =
        (const APPLE_BCM_WIFI_IOCTL_COMPLETION *)Item;
    uint16_t firmwareStatus = 0;
    uint16_t responseLength = 0;
    uint32_t responseBufferId = 0;

    /*
     * v47 OBSERVABILITY: EVERY IOCTL_CMPLT that reaches this handler is
     * counted and its transaction id / status recorded BEFORE the match
     * check, so "a completion arrived but carried the wrong id" is a value
     * in the record, never only a DbgPrint. Single-drainer token holds here
     * (this runs inside DrainRing), so the last-value stores cannot race;
     * the counters use Interlocked for uniformity with the file's doctrine.
     */
    (VOID)InterlockedIncrement(
        (volatile LONG *)&Context->StartTelemetry.ioctl_cmplt_seen);
    Context->StartTelemetry.ioctl_cmplt_last_trans_id =
        (uint32_t)completion->TransactionId;
    Context->StartTelemetry.ioctl_cmplt_last_status =
        (uint32_t)completion->Completion.Status;

    /*
     * The transaction id is the correlator; the completion's request_id is
     * the IOCTLRESP buffer's pktid and must NOT be compared against the
     * request's. See AppleBcmWifiParseIoctlCompletion()'s header comment for
     * why matching them made every IOCTL time out.
     */
    if (!AppleBcmWifiParseIoctlCompletion(completion, hw->NextTransactionId,
                                          &firmwareStatus, &responseLength,
                                          &responseBufferId)) {
        (VOID)InterlockedIncrement(
            (volatile LONG *)&Context->StartTelemetry.ioctl_cmplt_mismatches);
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "IOCTL completion carries transaction id %u, not the "
               "outstanding %u; dropping it rather than completing the wrong "
               "request\n",
               completion->TransactionId, hw->NextTransactionId);
        return;
    }
    /* Which posted response buffer the firmware consumed (msgbuf.c:905);
     * AppleBcmWifiHwIoctl() copies the payload out of that pool slot and
     * reposts it. Stored before the event so the waiter cannot observe the
     * completion without it. */
    hw->IoctlRespLastBufferId = responseBufferId;
    hw->IoctlStatus = firmwareStatus;
    hw->IoctlResponseLength = responseLength;
    InterlockedExchange(&hw->IoctlPending, 0);
    KeSetEvent(&hw->IoctlComplete, IO_NO_INCREMENT, FALSE);
}

static VOID
AppleBcmWifiHandleEvent(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                        const UCHAR *Item)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    const APPLE_BCM_WIFI_RX_EVENT *notification =
        (const APPLE_BCM_WIFI_RX_EVENT *)Item;
    struct apple_bcm_wifi_event event;
    ULONG bufferIndex = notification->Header.RequestId;
    const UCHAR *payload;
    ULONG length = notification->EventDataLength;

    if (bufferIndex >= APPLE_BCM_WIFI_EVENT_BUFFER_COUNT ||
        length > APPLE_BCM_WIFI_EVENT_BUFFER_SIZE) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "event notification names buffer %lu length %lu, outside the "
               "posted pool (%u x %u); dropping\n",
               bufferIndex, length, APPLE_BCM_WIFI_EVENT_BUFFER_COUNT,
               APPLE_BCM_WIFI_EVENT_BUFFER_SIZE);
        return;
    }
    payload = hw->EventPoolVirtual +
              (SIZE_T)bufferIndex * APPLE_BCM_WIFI_EVENT_BUFFER_SIZE;
    AppleBcmDartArenaReadBarrier();

    if (AppleBcmWifiParseEvent(payload, length, &event))
        AppleBcmWifiIndicateEvent(Context, &event);
    else
        HW_LOG(DPFLTR_WARNING_LEVEL, "%s",
               "event payload failed brcm OUI / subtype validation\n");

    /* Repost the buffer so the event channel does not starve. */
    (VOID)AppleBcmWifiPostControlBuffer(
        Context, APPLE_BCM_WIFI_MSG_EVENT_BUF_POST, bufferIndex,
        hw->EventPoolIova +
            (uint64_t)bufferIndex * APPLE_BCM_WIFI_EVENT_BUFFER_SIZE,
        APPLE_BCM_WIFI_EVENT_BUFFER_SIZE);
}

static VOID
AppleBcmWifiHandleRxComplete(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                             const UCHAR *Item, BOOLEAN *RxStaged,
                             BOOLEAN *RxReposted)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    const APPLE_BCM_WIFI_RX_COMPLETE *complete =
        (const APPLE_BCM_WIFI_RX_COMPLETE *)Item;
    ULONG bufferIndex = complete->Header.RequestId;
    ULONG dataLength = complete->DataLength;
    ULONG dataOffset = complete->DataOffset;
    const UCHAR *frame;

    if (bufferIndex >= APPLE_BCM_WIFI_RX_BUFFER_COUNT) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "RX completion names buffer %lu, outside the %u-entry pool\n",
               bufferIndex, APPLE_BCM_WIFI_RX_BUFFER_COUNT);
        return;
    }
    /* Overflow-safe containment inside the one buffer that was posted. */
    if (dataOffset > APPLE_BCM_WIFI_RX_BUFFER_SIZE ||
        dataLength > APPLE_BCM_WIFI_RX_BUFFER_SIZE - dataOffset ||
        dataLength == 0) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "RX completion offset/length %lu/%lu does not fit a %u-byte "
               "buffer; dropping\n",
               dataOffset, dataLength, APPLE_BCM_WIFI_RX_BUFFER_SIZE);
    } else {
        frame = hw->RxPoolVirtual +
                (SIZE_T)bufferIndex * APPLE_BCM_WIFI_RX_BUFFER_SIZE +
                dataOffset;
        AppleBcmDartArenaReadBarrier();
        if (AppleBcmWifiIndicateReceiveDeferred(Context, frame, dataLength) &&
            RxStaged != NULL)
            *RxStaged = TRUE;
    }

    /* Return the buffer to the device without ringing the doorbell per frame;
     * DrainRing rings the doorbell once for the whole batch. */
    if (AppleBcmWifiPostRxBufferEx(Context, bufferIndex, FALSE)) {
        if (hw->RxPostedCount < APPLE_BCM_WIFI_RX_BUFFER_COUNT)
            hw->RxPostedCount++;
        if (RxReposted != NULL)
            *RxReposted = TRUE;
    }
}

static VOID
AppleBcmWifiHandleTxStatus(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                           const UCHAR *Item)
{
    const APPLE_BCM_WIFI_TX_STATUS *status =
        (const APPLE_BCM_WIFI_TX_STATUS *)Item;
    struct apple_bcm_wifi_start_telemetry_v1 *telemetry =
        &Context->StartTelemetry;
    ULONG requestId = status->Header.RequestId;

    telemetry->tx_status_total++;
    telemetry->tx_status_last_request_id = requestId;
    telemetry->tx_status_last_completion = status->Completion.Status;
    telemetry->tx_status_last_flow_ring = status->Completion.FlowRingId;
    telemetry->tx_status_last_value = status->TxStatus;
    telemetry->tx_status_last_metadata_len = status->MetadataLength;
    if (status->Completion.Status != 0)
        telemetry->tx_status_completion_errors++;
    if (status->TxStatus != 0)
        telemetry->tx_status_nonzero++;
    if (requestId < APPLE_BCM_WIFI_TX_BUFFER_COUNT &&
        Context->Hardware.TxBufferIsDhcp[requestId] != 0) {
        Context->Hardware.TxBufferIsDhcp[requestId] = 0;
        telemetry->dhcp_tx_completed++;
        telemetry->dhcp_tx_last_request_id = requestId;
        telemetry->dhcp_tx_last_completion = status->Completion.Status;
        telemetry->dhcp_tx_last_status = status->TxStatus;
    }
    if (requestId < APPLE_BCM_WIFI_TX_BUFFER_COUNT &&
        InterlockedExchange(&Context->Hardware.TxBufferIsEapol[requestId], 0) !=
            0) {
        if (InterlockedDecrement(&Context->Hardware.PendingEapolTx) <= 0)
            KeSetEvent(&Context->Hardware.EapolTxIdle, IO_NO_INCREMENT, FALSE);
    }
    if (status->Completion.Status != 0) {
        HW_LOG(DPFLTR_INFO_LEVEL,
               "TX status for request %lu reports firmware status %u\n",
               status->Header.RequestId, status->Completion.Status);
    }
    /*
     * The bounce buffer is reclaimed by the round-robin allocator rather than
     * by this completion: with APPLE_BCM_WIFI_TX_BUFFER_COUNT (256) buffers and
     * a 512-entry flow ring the allocator cannot lap an in-flight buffer
     * before its slot is reused, and tying reclamation to TX status would make
     * a dropped completion leak buffers permanently.
     */
}

/*
 * Send one H2D mailbox word over whichever transport the firmware negotiated
 * -- a port of brcmf_pcie_send_mb_data() (pcie.c:876-922):
 *
 *   mb_via_ctl (shared v6+ without USE_MAILBOX, pcie.c:1841-1843): the word
 *   travels as a MSGBUF_TYPE_H2D_MAILBOX_DATA (0x23) message on the control
 *   submit ring (brcmf_msgbuf_h2d_mb_write(), msgbuf.c:1522-1550).
 *
 *   TCM-mailbox mode: write the word to htod_mb_data_addr, then ring the SB
 *   mailbox with a CONFIG-space write of 1 to SBMBX (0x98) (pcie.c:914-915).
 *   NOT H2DMailbox1 -- that is the host-ready doorbell, and ringing it here
 *   is what this driver used to do. (The rev<=13 double-write workaround is
 *   correctly not taken on this rev-74 part.)
 *
 * DELIBERATE divergence: the reference polls a pending htod word for up to
 * 1 s before overwriting (pcie.c:899-911). This function is reachable at
 * DISPATCH_LEVEL from the DPC, so it cannot sleep; a pending word is logged
 * and the send REFUSED rather than overwritten or waited on.
 */
static BOOLEAN
AppleBcmWifiSendMailboxData(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                            ULONG Data)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG pending = 0;

    if (hw->Shared.MailboxViaControlRing) {
        APPLE_BCM_WIFI_H2D_MAILBOX_DATA_MSG message;

        RtlZeroMemory(&message, sizeof(message));
        message.Header.Type = APPLE_BCM_WIFI_MSG_H2D_MAILBOX_DATA;
        /* ifidx = -1 in the reference (msgbuf.c:1541). */
        message.Header.InterfaceIndex = 0xffu;
        message.Header.RequestId = 0;
        message.Data = (uint32_t)Data;
        if (AppleBcmWifiRingSubmit(
                Context,
                &hw->CommonRings[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT],
                &message, sizeof(message))) {
            /* v47: the DS/D3 handshake receipt -- what went OUT. */
            (VOID)InterlockedIncrement(
                (volatile LONG *)&Context->StartTelemetry.h2d_mbdata_sent);
            Context->StartTelemetry.h2d_mbdata_last = (uint32_t)Data;
            return TRUE;
        }
        (VOID)InterlockedIncrement(
            (volatile LONG *)&Context->StartTelemetry.h2d_mbdata_refused);
        return FALSE;
    }

    if (hw->Shared.HostToDeviceMailboxAddress == 0 ||
        !TcmRead32(Context, hw->Shared.HostToDeviceMailboxAddress, &pending)) {
        (VOID)InterlockedIncrement(
            (volatile LONG *)&Context->StartTelemetry.h2d_mbdata_refused);
        return FALSE;
    }
    if (pending != 0) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "H2D mailbox transaction 0x%04lx still pending; dropping "
               "0x%04lx rather than overwriting it\n",
               pending, Data);
        (VOID)InterlockedIncrement(
            (volatile LONG *)&Context->StartTelemetry.h2d_mbdata_refused);
        return FALSE;
    }
    if (!TcmWrite32(Context, hw->Shared.HostToDeviceMailboxAddress, Data) ||
        !NT_SUCCESS(AppleBcmWifiConfigWrite32(
            Context, APPLE_BCM_WIFI_PCI_CFG_SBMBX, 1u))) {
        (VOID)InterlockedIncrement(
            (volatile LONG *)&Context->StartTelemetry.h2d_mbdata_refused);
        return FALSE;
    }
    (VOID)InterlockedIncrement(
        (volatile LONG *)&Context->StartTelemetry.h2d_mbdata_sent);
    Context->StartTelemetry.h2d_mbdata_last = (uint32_t)Data;
    return TRUE;
}

/*
 * Act on one D2H mailbox word, whichever transport delivered it (the TCM
 * dtoh word via AppleBcmWifiHandleMailboxData(), or a 0x24 message on the
 * control complete ring). Mirrors brcmf_pcie_handle_mb_data()
 * (pcie.c:925-964) for the bits this driver understands.
 */
static VOID
AppleBcmWifiProcessMailboxData(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               ULONG Data)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;

    if (Data == 0)
        return;
    /* v47: the DS/D3 handshake receipt -- what came IN. Counts every D2H
     * mailbox word whichever transport carried it (TCM dtoh word or a 0x24
     * message on the control-complete ring), so a deep-sleep request the
     * firmware sent before going quiet is a value in the record. */
    (VOID)InterlockedIncrement(
        (volatile LONG *)&Context->StartTelemetry.d2h_mbdata_seen);
    Context->StartTelemetry.d2h_mbdata_last = (uint32_t)Data;
    if ((Data & APPLE_BCM_WIFI_D2H_DEV_FWHALT) != 0) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "firmware signalled FWHALT: the radio firmware has trapped. "
               "The datapath is dead until the device is reset\n");
        hw->FirmwareRunning = FALSE;
    }
    if ((Data & APPLE_BCM_WIFI_D2H_DEV_DS_ENTER_REQ) != 0) {
        /* Acknowledge the deep-sleep request so the firmware is not left
         * waiting; brcmf_pcie_handle_mb_data() does the same. */
        if (!AppleBcmWifiSendMailboxData(Context,
                                         APPLE_BCM_WIFI_H2D_HOST_DS_ACK)) {
            HW_LOG(DPFLTR_WARNING_LEVEL, "%s",
                   "deep-sleep ack could not be sent; the firmware may park "
                   "waiting for it\n");
        }
    }
    if ((Data & APPLE_BCM_WIFI_D2H_DEV_DS_EXIT_NOTE) != 0)
        HW_LOG(DPFLTR_INFO_LEVEL, "%s", "firmware left deep sleep\n");
}

/* Drain one completion ring (looping across wrap / mid-drain completions). */
static ULONG
AppleBcmWifiDrainRing(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                      PAPPLE_BCM_WIFI_RING Ring)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG totalProcessed = 0;
    ULONG pass;
    BOOLEAN rxStaged = FALSE;
    BOOLEAN rxReposted = FALSE;
    BOOLEAN txCompleted = FALSE;

    if (!Ring->Live || Ring->Virtual == NULL)
        return 0;

    for (pass = 0; pass < 4u; pass++) {
        ULONG processed = 0;
        uint16_t available;
        uint16_t first = 0;

        AppleBcmWifiRingSyncFromDevice(Context, Ring);
        available = AppleBcmWifiRingReadAvailable(&Ring->State, &first);
        if (available == 0)
            break;

        AppleBcmDartArenaReadBarrier();
        while (available-- > 0) {
            const UCHAR *item = Ring->Virtual +
                                (SIZE_T)first * Ring->State.item_len +
                                hw->RxDataOffset;
            uint8_t type = item[0];

            if (Ring->Id == (uint16_t)APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE) {
                (VOID)InterlockedIncrement(
                    (volatile LONG *)&Context->StartTelemetry
                        .d2h_ctl_msgs_drained);
                Context->StartTelemetry.d2h_ctl_last_msgtype = (uint32_t)type;
            }

            switch (type) {
            case APPLE_BCM_WIFI_MSG_IOCTL_COMPLETE:
                AppleBcmWifiHandleIoctlCompletion(Context, item);
                break;
            case APPLE_BCM_WIFI_MSG_WL_EVENT:
                AppleBcmWifiHandleEvent(Context, item);
                break;
            case APPLE_BCM_WIFI_MSG_RX_COMPLETE:
                AppleBcmWifiHandleRxComplete(Context, item, &rxStaged,
                                             &rxReposted);
                break;
            case APPLE_BCM_WIFI_MSG_TX_STATUS:
                AppleBcmWifiHandleTxStatus(Context, item);
                txCompleted = TRUE;
                break;
            case APPLE_BCM_WIFI_MSG_IOCTL_PTR_REQUEST_ACK:
                break;
            case APPLE_BCM_WIFI_MSG_FLOW_RING_CREATE_CMPLT:
            case APPLE_BCM_WIFI_MSG_FLOW_RING_DELETE_CMPLT: {
                const APPLE_BCM_WIFI_FLOWRING_RESPONSE *response =
                    (const APPLE_BCM_WIFI_FLOWRING_RESPONSE *)item;

                HW_LOG(DPFLTR_INFO_LEVEL,
                       "flow-ring %s completion: status=%u ring=%u\n",
                       type == APPLE_BCM_WIFI_MSG_FLOW_RING_CREATE_CMPLT
                           ? "create"
                           : "delete",
                       response->Completion.Status,
                       response->Completion.FlowRingId);
                if (type == APPLE_BCM_WIFI_MSG_FLOW_RING_CREATE_CMPLT &&
                    response->Completion.Status == 0) {
                    if (response->Completion.FlowRingId ==
                        Context->Hardware.TxUnicastFlowRingId)
                        Context->Hardware.TxUnicastFlowRingLive = TRUE;
                    else if (response->Completion.FlowRingId ==
                             Context->Hardware.TxFlowRingId)
                        Context->Hardware.TxFlowRingLive = TRUE;
                } else if (type == APPLE_BCM_WIFI_MSG_FLOW_RING_DELETE_CMPLT &&
                           response->Completion.FlowRingId ==
                               Context->Hardware.TxUnicastFlowRingId) {
                    Context->Hardware.TxUnicastFlowRingDeleted = TRUE;
                }
                break;
            }
            case APPLE_BCM_WIFI_MSG_GEN_STATUS: {
                const APPLE_BCM_WIFI_STATUS_REPORT *report =
                    (const APPLE_BCM_WIFI_STATUS_REPORT *)item;

                if (report->Completion.Status != 0) {
                    HW_LOG(DPFLTR_ERROR_LEVEL,
                           "firmware reported general error %u\n",
                           report->Completion.Status);
                }
                break;
            }
            case APPLE_BCM_WIFI_MSG_RING_STATUS: {
                const APPLE_BCM_WIFI_STATUS_REPORT *report =
                    (const APPLE_BCM_WIFI_STATUS_REPORT *)item;

                if (report->Completion.Status != 0) {
                    HW_LOG(DPFLTR_ERROR_LEVEL,
                           "firmware reported ring %u error %u\n",
                           report->Completion.FlowRingId,
                           report->Completion.Status);
                }
                break;
            }
            case APPLE_BCM_WIFI_MSG_D2H_MAILBOX_DATA: {
                const APPLE_BCM_WIFI_D2H_MAILBOX_DATA_MSG *mailbox =
                    (const APPLE_BCM_WIFI_D2H_MAILBOX_DATA_MSG *)item;

                AppleBcmWifiProcessMailboxData(Context, mailbox->Data);
                break;
            }
            default:
                HW_LOG(DPFLTR_WARNING_LEVEL,
                       "unhandled D2H message type 0x%02x on ring %u\n", type,
                       Ring->Id);
                break;
            }
            processed++;
            first = (uint16_t)((first + 1u) % Ring->State.depth);
        }

        AppleBcmWifiRingCompleteRead(&Ring->State, (uint16_t)processed);
        (VOID)AppleBcmWifiRingIndexWrite16(Context, Ring->ReadIndexSlot,
                                           Ring->State.read_index);
        totalProcessed += processed;
    }

    if (rxReposted)
        AppleBcmWifiRingDoorbell(Context);
    if (rxStaged)
        AppleBcmWifiFlushRxNotification(Context);
    if (txCompleted)
        AppleBcmWifiNotifyTxSpaceAvailable(Context);
    return totalProcessed;
}

/*
 * The DPC's and the bounded waits' sweep. It takes the same single-drainer
 * token the poll timer takes (0.32.0.0) -- see hw->DrainBusy. It passes
 * FirmwareMayPost = 1 rather than HostReady because its own proof is stronger
 * and different: this path runs either from a claimed interrupt (a doorbell
 * bit was set, which firmware cannot do before it is posting) or from inside a
 * command's own bounded wait, where the command has already been submitted to
 * a live ring. Requiring HostReady here instead would have silently disabled
 * the bring-up IOCTL path, which runs before the host-ready doorbell.
 */
static VOID
AppleBcmWifiHwServiceRingsHeld(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context);

/* The DPC and the IOCTL wait reach the rings through here. Held under
 * HwRundown so EvtDeviceD0Exit cannot close the BAR gate mid-sweep; a sweep
 * that arrives after D0Exit started draining is skipped, not run. */
VOID
AppleBcmWifiHwServiceRings(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    if (!AppleBcmWifiHwAccessBegin(Context))
        return;
    AppleBcmWifiHwServiceRingsHeld(Context);
    AppleBcmWifiHwAccessEnd(Context);
}

static VOID
AppleBcmWifiHwServiceRingsHeld(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG index;
    ULONG processed = 0;
    LONG token;

    /*
     * MSGBUF INSTRUMENTATION (0.53.0.0). STAMP ONLY, NEVER PUBLISH.
     *
     * This function is reachable at DISPATCH_LEVEL from the DPC, and
     * AppleBcmWifiPublishTelemetry() does registry I/O -- it would refuse
     * here, and a flush placed here would be the bug it refuses to commit.
     * So these are Interlocked counters on the hardware block, copied into
     * the record by the next PASSIVE-level publish.
     *
     * The entry count is taken BEFORE the single-drainer gate on purpose: a
     * pass count that climbs while the sweep count stays flat is the token
     * being lost to the poll timer, which reads completely differently from
     * a sweep that ran and found the ring empty.
     */
    (VOID)InterlockedIncrement(&hw->ServiceRingsPasses);
    AppleBcmWifiMsgbufReceipt(Context,
                              APPLE_BCM_WIFI_MSGBUF_SERVICE_RINGS_ENTERED);

    token = InterlockedCompareExchange(&hw->DrainBusy, 1, 0);
    if (!AppleBcmWifiPollShouldDrain(hw->RingsLive ? 1 : 0, 1,
                                     token == 0 ? 1 : 0)) {
        if (token == 0)
            InterlockedExchange(&hw->DrainBusy, 0);
        else
            (VOID)InterlockedIncrement(&hw->DrainCollisions);
        return;
    }
    {
        static const ULONG kDrainOrder[3] = {
            APPLE_BCM_WIFI_RING_D2H_RX_COMPLETE,
            APPLE_BCM_WIFI_RING_D2H_TX_COMPLETE,
            APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE,
        };
        for (index = 0; index < RTL_NUMBER_OF(kDrainOrder); index++) {
            processed += AppleBcmWifiDrainRing(
                Context, &hw->CommonRings[kDrainOrder[index]]);
        }
    }
    /* How many messages this sweep actually CONSUMED. The return value used
     * to be discarded here, which is why the record could not tell "the
     * completion was never produced" from "it was produced and this drain
     * never saw it". */
    if (processed != 0)
        (VOID)InterlockedExchangeAdd(&hw->ServiceRingsMessages,
                                     (LONG)processed);
    (VOID)InterlockedIncrement(&hw->ServiceRingsSweeps);
    (VOID)InterlockedIncrement(&hw->DpcDrains);
    InterlockedExchange(&hw->DrainBusy, 0);
}

/* ==========================================================================
 * Interrupts
 * ========================================================================== */

/*
 * The ISR mirrors brcmf_pcie_quick_check_isr() + the acknowledge half of
 * brcmf_pcie_isr_thread() (pcie.c:928-963):
 *
 *   status = read(mailboxint);
 *   if (!status) return NOT_OURS;          <- positive identification
 *   write(mailboxmask, 0);                 <- mask
 *   write(mailboxint, status);             <- acknowledge (write-1-to-clear)
 *
 * The mask/ack registers are the rev-selected pair established in
 * AppleBcmWifiHwIdentify() from the live PCIe2 core revision, not from an
 * assumption about which chip this is.
 *
 * NOTE ON IRQL. These registers live behind the config-space BAR0 window, and
 * BUS_INTERFACE_STANDARD's Get/SetBusData is not documented as safe above
 * DISPATCH_LEVEL. A WDFINTERRUPT ISR runs at the device IRQL, which is
 * higher. So the ISR never moves the window -- it uses Pcie2Read32Latched() /
 * Pcie2Write32Latched(), bare BAR0 + offset accesses that are legal at any
 * IRQL because AppleBcmWifiHwLatchPcie2Window() pointed the window at the
 * PCIe2 core before the interrupt was ever connected and nothing moves it
 * afterwards. This mirrors brcmfmac, whose ISR is likewise a plain
 * `devinfo->regs + offset` read after a single select_core(PCIE2)
 * (pcie.c:2192-2193).
 *
 * THIS COMMENT USED TO SAY the ISR reads through "the fixed PCIe-enum
 * aperture at BAR0+0x2000". It does not and never did -- the code has always
 * used the latched window -- and the justification it gave for that aperture
 * ("a documented fixed window in brcmfmac, unlike the +0x3000 ChipCommon
 * claim") is the exact inverse of what the evidence says: m1n1's tracer shows
 * BOTH +0x2000 and +0x3000 are fixed apertures on this part, while brcmfmac
 * never uses either. See the correction above AppleBcmWifiHwLatchPcie2Window().
 */

BOOLEAN
AppleBcmWifiHwIsr(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                  BOOLEAN MessageSignaled)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG status = 0u;
    BOOLEAN readable;
    ULONG understood;

    if (!hw->ChipIdentified || AppleBcmWifiHwBarGateIsClosed(Context))
        return FALSE;

    understood = hw->Reg.IntD2HDoorbell | hw->Reg.IntFn0;
    readable = Pcie2Read32(Context, hw->Reg.MailboxInt, &status);
    if (!AppleBcmWifiShouldClaimInterrupt(MessageSignaled ? 1 : 0,
                                          readable ? 1 : 0, status,
                                          understood)) {
        if (readable)
            InterlockedIncrement(&hw->InterruptsSpurious);
        return FALSE;
    }

    /* Dedicated MSI is positive ownership. Firmware on this path can clear
     * MAILBOXINT before the ISR runs, so zero status is normal and must still
     * wake the boot waiter/DPC. A nonzero status is masked and W1C-acked for
     * both MSI and line delivery. */
    if (readable && status != 0u) {
        (VOID)Pcie2Write32(Context, hw->Reg.MailboxMask, 0u);
        (VOID)Pcie2Write32(Context, hw->Reg.MailboxInt, status);
    }

    InterlockedExchange(&hw->LastMailboxStatus, (LONG)status);
    InterlockedIncrement(&hw->InterruptsClaimed);
    hw->InterruptSeen = TRUE;
    return TRUE;
}

/* Handle the FN0 (mailbox-data) half of an interrupt: the firmware's
 * deep-sleep and halt notifications, delivered as a TCM dtoh word. This
 * function owns only the TRANSPORT -- read the word and consume it so the
 * firmware can post the next one (pcie.c:927-934); acting on the bits is
 * AppleBcmWifiProcessMailboxData(), shared with the 0x24 control-ring
 * path, so an ack goes back over the negotiated transport (SBMBX or the
 * 0x23 message), never over the host-ready doorbell this path used to
 * ring. */
static VOID
AppleBcmWifiHandleMailboxData(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG data = 0;

    if (hw->Shared.DeviceToHostMailboxAddress == 0 ||
        !TcmRead32(Context, hw->Shared.DeviceToHostMailboxAddress, &data) ||
        data == 0)
        return;
    /* Consume it so the firmware can post the next one. */
    (VOID)TcmWrite32(Context, hw->Shared.DeviceToHostMailboxAddress, 0);

    AppleBcmWifiProcessMailboxData(Context, data);
}

VOID
AppleBcmWifiHwDpc(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG status = (ULONG)InterlockedExchange(&hw->LastMailboxStatus, 0);

    InterlockedIncrement(&hw->DpcRuns);

    /* The mailbox word, the ring sweep and the re-arm all reach the BARs:
     * one rundown hold covers the three, so D0Exit cannot close the gate
     * between them. A DPC that runs after D0Exit started does nothing. */
    if (!AppleBcmWifiHwAccessBegin(Context))
        return;

    if ((status & hw->Reg.IntFn0) != 0)
        AppleBcmWifiHandleMailboxData(Context);

    AppleBcmWifiHwServiceRingsHeld(Context);

    /* Re-arm. brcmf_pcie_intr_enable() writes mailboxmask = d2h_db | fn0. */
    if (hw->FirmwareRunning) {
        (VOID)Pcie2Write32(Context, hw->Reg.MailboxMask,
                          hw->Reg.IntD2HDoorbell | hw->Reg.IntFn0);
    }
    AppleBcmWifiHwAccessEnd(Context);
}

/*
 * One PASSIVE-LEVEL tick of the poll fallback. Same drain the DPC performs,
 * minus the mask re-arm (nothing was masked -- no interrupt was claimed),
 * plus the device-to-host mailbox data that the DPC only reads when an FN0
 * bit told it to. Polled, there is no status word to consult, so the mailbox
 * word itself is the check: AppleBcmWifiHandleMailboxData() returns quietly
 * when it reads 0, which is one window move per tick on the backplane
 * backend.
 *
 * CHANGED 0.32.0.0: this used to be gated on !InterruptSeen, which turned the
 * poll into a permanent no-op after the FIRST claimed interrupt. That is the
 * failure AppleBcmBluetooth 0.17.0.0 explicitly designed against ("an
 * interrupt path that works for command replies but drops one unsolicited
 * message would strand exactly the event this whole change exists to
 * deliver"). The single-drainer requirement is now met by a token instead of
 * by surrender; see hw->DrainBusy and AppleBcmWifiPollShouldDrain().
 */
static ULONG
AppleBcmWifiHwPollServiceHeld(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context);

/* One poll tick, held under HwRundown (see AppleBcmWifiHwServiceRings). */
ULONG
AppleBcmWifiHwPollService(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ULONG processed;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
        return 0;
    if (!AppleBcmWifiHwAccessBegin(Context))
        return 0;
    processed = AppleBcmWifiHwPollServiceHeld(Context);
    AppleBcmWifiHwAccessEnd(Context);
    return processed;
}

static ULONG
AppleBcmWifiHwPollServiceHeld(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG processed = 0;
    ULONG index;
    LONG token;

    /*
     * MSGBUF INSTRUMENTATION (0.53.0.0). The poll timer is started BEFORE
     * GET_VERSION is issued and shares the single-drainer token with
     * AppleBcmWifiHwServiceRings(), so it can consume the very completion the
     * IOCTL is waiting for. Counting it is what makes
     * service_rings_messages == 0 mean "nobody consumed it" rather than
     * "somebody else did".
     */
    (VOID)InterlockedIncrement(&hw->PollServicePasses);
    AppleBcmWifiMsgbufReceipt(Context,
                              APPLE_BCM_WIFI_MSGBUF_POLL_SERVICE_ENTERED);

    token = InterlockedCompareExchange(&hw->DrainBusy, 1, 0);
    if (!AppleBcmWifiPollShouldDrain(hw->RingsLive ? 1 : 0,
                                     hw->HostReady ? 1 : 0,
                                     token == 0 ? 1 : 0)) {
        if (token == 0)
            InterlockedExchange(&hw->DrainBusy, 0);
        else
            (VOID)InterlockedIncrement(&hw->DrainCollisions);
        return 0;
    }

    {
        static const ULONG kDrainOrder[3] = {
            APPLE_BCM_WIFI_RING_D2H_RX_COMPLETE,
            APPLE_BCM_WIFI_RING_D2H_TX_COMPLETE,
            APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE,
        };
        for (index = 0; index < RTL_NUMBER_OF(kDrainOrder); index++) {
            processed += AppleBcmWifiDrainRing(
                Context, &hw->CommonRings[kDrainOrder[index]]);
        }
    }
    if (processed != 0)
        (VOID)InterlockedExchangeAdd(&hw->PollServiceMessages,
                                     (LONG)processed);
    if (hw->FirmwareRunning)
        AppleBcmWifiHandleMailboxData(Context);
    (VOID)InterlockedIncrement(&hw->PollDrains);
    InterlockedExchange(&hw->DrainBusy, 0);
    return processed;
}

/*
 * Mark how far AppleBcmWifiHwStartDatapath() has got, and publish it WITHOUT
 * forcing the hive (0.54.0.0).
 *
 * 0.53 gen 93 stopped somewhere inside this function, after the first
 * doorbell and before anything published again -- a region that runs up to
 * 265 ring submits, an interrupt unmask and the host-ready doorbell, and the
 * record could name none of it. Each step is stamped once the step has
 * COMPLETED, so the record names the last thing that finished and the fault
 * is in whatever comes next.
 *
 * Deliberately NOT flushed. The value still reaches the registry; only the
 * synchronous write-through is skipped. Six ZwFlushKey calls inside a PnP
 * start callback would be a new hazard of exactly the kind that keeps
 * costing this driver boots, and the two flushes that bracket the first
 * doorbell already cover the case where the machine does not survive.
 */
static VOID
AppleBcmWifiHwSetDatapathStep(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                              uint32_t Step)
{
    Context->StartTelemetry.datapath_step = Step;
    Context->StartTelemetry.datapath_event_posted =
        (uint32_t)Context->Hardware.EventPostedCount;
    Context->StartTelemetry.datapath_rx_posted =
        (uint32_t)Context->Hardware.RxPostedCount;
    AppleBcmWifiHwPublishTelemetryAtSite(
        Context, APPLE_BCM_WIFI_PUBLISH_SITE_DATAPATH_STEP, FALSE);
}

/* ==========================================================================
 * Stage 6: start the datapath
 * ========================================================================== */

NTSTATUS
AppleBcmWifiHwStartDatapath(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG index;
    ULONG rxTarget;
    NTSTATUS status;

    if (!hw->RingsLive)
        return STATUS_INVALID_DEVICE_STATE;

    /*
     * Latch the BAR0 window on the PCIe2 core BEFORE anything rings a doorbell
     * or unmasks an interrupt, mirroring brcmfmac's select_core(PCIE2)
     * immediately ahead of request_irq (pcie.c:2192-2193). Every mailbox and
     * doorbell access from here on is IRQL-independent.
     *
     * EXCEPT on the backplane TCM backend, where the latch would be
     * self-defeating: the config-0x80 window is that backend's ONLY route to
     * the ring indices, and TcmBackplaneChunk() refuses every access once
     * Pcie2WindowLatched is set -- so latching here would carry the boot to
     * exactly this point and then starve the datapath of its own indices.
     * There the doorbell/mask path is the FIXED BAR0+0x2000 aperture instead,
     * armed only after a live cross-check against the windowed path, the
     * window stays free for TCM, and the whole datapath runs polled at
     * PASSIVE_LEVEL. The ISR stays fail-closed by construction: its latched
     * accessors refuse while the window is unlatched, so an MSI that arrives
     * anyway is left unclaimed rather than serviced against a moving window.
     */
    /* Firmware boot already verified and armed the fixed PCIe2 aperture. It
     * remains valid at device IRQL and does not compete with config 0x80. */
    if (!hw->FixedPcie2Verified) {
        status = AppleBcmWifiHwVerifyFixedPcie2Aperture(Context);
        if (!NT_SUCCESS(status))
            return status;
    }

    AppleBcmWifiHwSetDatapathStep(Context,
                                  APPLE_BCM_WIFI_DATAPATH_STEP_ENTERED);

    /*
     * Post the IOCTL-response POOL and the event buffers (0.70.0.0).
     *
     * The reference posts BRCMF_MSGBUF_MAX_IOCTLRESPBUF_POST == 8 dedicated
     * response buffers (msgbuf.c:85, brcmf_msgbuf_rxbuf_ioctlresp_post
     * msgbuf.c:1122-1128), each carrying its own pktid in request_id
     * (msgbuf.c:1104); the IOCTL completion names the consumed buffer by
     * that id (msgbuf.c:905). This driver posted ONE -- and it was the
     * request buffer itself. Now: pool buffer i is posted with RequestId ==
     * i, the request buffer is never posted as a response buffer, and the
     * count that actually landed is recorded (a partial post is tolerated
     * exactly as brcmf_msgbuf_rxbuf_ctrl_post tolerates it; ZERO posted is
     * refused because a GET with no response buffer can only time out).
     */
    {
        ULONG posted = 0;

        for (index = 0; index < APPLE_BCM_WIFI_IOCTLRESP_BUFFER_COUNT;
             index++) {
            if (!AppleBcmWifiPostControlBuffer(
                    Context, APPLE_BCM_WIFI_MSG_IOCTLRESP_BUF_POST, index,
                    hw->IoctlRespPoolIova +
                        (uint64_t)index * APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE,
                    (uint16_t)APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE))
                break;
            posted++;
        }
        Context->StartTelemetry.ioctlresp_posted = posted;
        if (posted == 0) {
            HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
                   "could not post any IOCTL response buffer\n");
            return STATUS_DEVICE_NOT_READY;
        }
        HW_LOG(DPFLTR_INFO_LEVEL,
               "posted %lu of %u IOCTL response buffer(s)\n", posted,
               APPLE_BCM_WIFI_IOCTLRESP_BUFFER_COUNT);
    }
    AppleBcmWifiHwSetDatapathStep(
        Context, APPLE_BCM_WIFI_DATAPATH_STEP_IOCTLRESP_POSTED);
    for (index = 0; index < APPLE_BCM_WIFI_EVENT_BUFFER_COUNT; index++) {
        if (!AppleBcmWifiPostControlBuffer(
                Context, APPLE_BCM_WIFI_MSG_EVENT_BUF_POST, index,
                hw->EventPoolIova +
                    (uint64_t)index * APPLE_BCM_WIFI_EVENT_BUFFER_SIZE,
                (uint16_t)APPLE_BCM_WIFI_EVENT_BUFFER_SIZE))
            break;
        hw->EventPostedCount++;
    }
    HW_LOG(DPFLTR_INFO_LEVEL, "posted %lu event buffer(s)\n",
           hw->EventPostedCount);
    AppleBcmWifiHwSetDatapathStep(
        Context, APPLE_BCM_WIFI_DATAPATH_STEP_EVENT_BUFFERS_POSTED);

    /*
     * Post RX buffers, bounded by both the local pool and the firmware's own
     * max_rxbufpost. Exceeding the firmware's limit is a protocol error, so
     * the smaller of the two wins.
     */
    rxTarget = hw->MaxRxBufPost < APPLE_BCM_WIFI_RX_BUFFER_COUNT
                   ? hw->MaxRxBufPost
                   : APPLE_BCM_WIFI_RX_BUFFER_COUNT;
    for (index = 0; index < rxTarget; index++) {
        if (!AppleBcmWifiPostRxBufferEx(Context, index, FALSE))
            break;
        hw->RxPostedCount++;
    }
    if (hw->RxPostedCount != 0)
        AppleBcmWifiRingDoorbell(Context);
    HW_LOG(DPFLTR_INFO_LEVEL,
           "posted %lu of %lu RX buffer(s) (firmware max_rxbufpost=%u)\n",
           hw->RxPostedCount, rxTarget, hw->MaxRxBufPost);
    if (hw->RxPostedCount == 0) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "no RX buffer could be posted; the receive path cannot work\n");
        return STATUS_DEVICE_NOT_READY;
    }

    AppleBcmWifiHwSetDatapathStep(
        Context, APPLE_BCM_WIFI_DATAPATH_STEP_RX_BUFFERS_POSTED);

    /* Unmask the mailbox interrupt before host-ready, so the very first
     * doorbell cannot be missed. */
    Pcie2Write32(Context, hw->Reg.MailboxMask,
                 hw->Reg.IntD2HDoorbell | hw->Reg.IntFn0);
    AppleBcmWifiHwSetDatapathStep(
        Context, APPLE_BCM_WIFI_DATAPATH_STEP_MAILBOX_UNMASKED);

    /*
     * Host-ready. brcmf_pcie_hostready() (pcie.c:921-927) rings h2d_mailbox_1
     * but only when the firmware advertised BRCMF_PCIE_SHARED_HOSTRDY_DB1;
     * otherwise the doorbell would go to a firmware that is not listening for
     * it.
     */
    /*
     * PHANTOM #11 (0.59.0.0). The HOST_READY_DONE marker and
     * hw->HostReady = TRUE used to sit outside this if/else, so datapath_step
     * said "host ready done" whether or not any doorbell was written -- a
     * step named for a conditional action and stamped unconditionally. Gen
     * 109 was read as proof host-ready had been signalled on the strength of
     * it. It never was proof.
     *
     * The receipt now distinguishes REACHED from WRITTEN, records whether the
     * firmware ADVERTISED the bit, and straddles the MMIO write so a store
     * that does not return is separable from one never attempted.
     */
    Context->StartTelemetry.firmware_shared_flags = (uint32_t)hw->Shared.Flags;
    Context->StartTelemetry.firmware_shared_version =
        (uint32_t)hw->Shared.Version;
    Context->StartTelemetry.host_ready_mailbox_address =
        (uint32_t)hw->Reg.H2DMailbox1;
    Context->StartTelemetry.host_ready_state = APPLE_BCM_WIFI_HOST_READY_REACHED;

    {
        BOOLEAN advertised =
            (hw->Shared.Flags & APPLE_BCM_WIFI_SHARED_HOST_READY_DB1) != 0;
        BOOLEAN forced =
            !advertised &&
            AppleBcmWifiHwReadParameterUlong(
                APPLE_BCM_WIFI_REG_HOST_READY_FORCE, 0u) != 0u;

        if (advertised)
            Context->StartTelemetry.host_ready_state |=
                APPLE_BCM_WIFI_HOST_READY_ADVERTISED;

        if (advertised || forced) {
            Context->StartTelemetry.host_ready_state |=
                APPLE_BCM_WIFI_HOST_READY_WRITTEN;
            if (forced)
                Context->StartTelemetry.host_ready_state |=
                    APPLE_BCM_WIFI_HOST_READY_FORCED;
            Pcie2Write32(Context, hw->Reg.H2DMailbox1, 1);
            Context->StartTelemetry.host_ready_state |=
                APPLE_BCM_WIFI_HOST_READY_RETURNED;
            HW_LOG(DPFLTR_INFO_LEVEL,
                   "host-ready signalled on H2D mailbox 1 (0x%03lx)%s\n",
                   (ULONG)hw->Reg.H2DMailbox1,
                   forced ? " -- FORCED by HostReadyForce, the firmware did "
                            "NOT advertise HOSTRDY_DB1"
                          : "");
        } else {
            Context->StartTelemetry.host_ready_state |=
                APPLE_BCM_WIFI_HOST_READY_SKIPPED;
            HW_LOG(DPFLTR_WARNING_LEVEL,
                   "firmware did not advertise HOSTRDY_DB1 (shared flags "
                   "0x%08lx); NO host-ready doorbell was written. msgbuf "
                   "firmware that is waiting for it will consume nothing, "
                   "which looks exactly like a dead transport. Set "
                   "HostReadyForce=1 to test that\n",
                   (ULONG)hw->Shared.Flags);
        }
    }

    AppleBcmWifiHwSetDatapathStep(
        Context, APPLE_BCM_WIFI_DATAPATH_STEP_HOST_READY_DONE);
    hw->HostReady = TRUE;
    AppleBcmWifiHwSetDatapathStep(Context,
                                  APPLE_BCM_WIFI_DATAPATH_STEP_COMPLETE);
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * IOCTL channel
 * ========================================================================== */

static NTSTATUS
AppleBcmWifiHwIoctlHeld(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                        uint32_t Command, const void *Input,
                        uint16_t InputLength, void *Output,
                        uint16_t OutputLength, uint16_t *ResponseLength);

/*
 * Every firmware command runs under HwRundown, from submit to the last
 * response copy (0.149.0.0). The crash this closes: a WDI work item sat in
 * the bounded wait below -- polling the rings and, on timeout, dumping the
 * firmware console byte by byte through the BAR0 window -- while the
 * framework took the device out of D0 underneath it. EvtDeviceD0Exit now
 * waits for the holder; a command issued after D0Exit started gets
 * STATUS_POWER_STATE_INVALID with no device access, and the WDI callers
 * already complete their WiFiCx request on any failure status.
 */
/* One reminder for a missed doorbell. Only use verified DMA indices and
 * the fixed PCIe aperture. Never post a second copy of a firmware command. */
static VOID
AppleBcmWifiNudgeControlRing(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    PAPPLE_BCM_WIFI_RING tx =
        &hw->CommonRings[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT];
    PAPPLE_BCM_WIFI_RING rx =
        &hw->CommonRings[APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE];
    USHORT tw, tr, rw, rr;

    if ((Context->ChipCommonId & 0xffffu) != APPLE_BCM_WIFI_CHIP_ID_4387 ||
        !hw->DmaIndexMode || !hw->FixedPcie2Verified || !hw->RingsLive ||
        !hw->HostReady || !hw->FirmwareRunning || !tx->Live || !rx->Live ||
        !AppleBcmWifiRingIndexRead16(Context, tx->WriteIndexSlot, &tw) ||
        !AppleBcmWifiRingIndexRead16(Context, tx->ReadIndexSlot, &tr) ||
        !AppleBcmWifiRingIndexRead16(Context, rx->WriteIndexSlot, &rw) ||
        !AppleBcmWifiRingIndexRead16(Context, rx->ReadIndexSlot, &rr) ||
        tw >= tx->State.depth || tr >= tx->State.depth ||
        rw >= rx->State.depth || tw == tr || rw != rr ||
        InterlockedCompareExchange(&hw->IoctlPending, 0, 0) == 0)
        return;
    AppleBcmDartArenaWriteBarrier();
    AppleBcmWifiRingDoorbell(Context);
}

NTSTATUS
AppleBcmWifiHwIoctl(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, uint32_t Command,
                    const void *Input, uint16_t InputLength, void *Output,
                    uint16_t OutputLength, uint16_t *ResponseLength)
{
    NTSTATUS status;

    if (InterlockedCompareExchange(&Context->RuntimeRecoveryInProgress, 0, 0) !=
            0 &&
        PsGetCurrentThread() != Context->RuntimeRecoveryThread) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (!AppleBcmWifiHwAccessBegin(Context)) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "command %u refused: the device is leaving D0 (D0Exit has "
               "started); no device access issued\n",
               Command);
        return STATUS_POWER_STATE_INVALID;
    }
    status = AppleBcmWifiHwIoctlHeld(Context, Command, Input, InputLength,
                                     Output, OutputLength, ResponseLength);
    AppleBcmWifiHwAccessEnd(Context);
    return status;
}

static NTSTATUS
AppleBcmWifiHwIoctlHeld(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                        uint32_t Command, const void *Input,
                        uint16_t InputLength, void *Output,
                        uint16_t OutputLength, uint16_t *ResponseLength)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    APPLE_BCM_WIFI_IOCTL_REQUEST request;
    ULONG waited;
    NTSTATUS status = STATUS_SUCCESS;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (InputLength > APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE ||
        OutputLength > APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE)
        return STATUS_INVALID_PARAMETER;

    KeWaitForSingleObject(&hw->IoctlMutex, Executive, KernelMode, FALSE, NULL);

    if (!hw->HostReady || !hw->FirmwareRunning) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Exit;
    }
    if (InterlockedCompareExchange(&hw->IoctlPending, 1, 0) != 0) {
        /* One outstanding IOCTL at a time: the firmware's msgbuf IOCTL channel
         * is single-threaded and matching completions to requests relies on a
         * unique in-flight transaction id. */
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }

    hw->NextRequestId++;
    hw->NextTransactionId++;
    if (hw->NextTransactionId == 0)
        hw->NextTransactionId = 1;

    RtlZeroMemory(hw->IoctlVirtual, APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE);
    if (Input != NULL && InputLength != 0)
        RtlCopyMemory(hw->IoctlVirtual, Input, InputLength);
    AppleBcmDartArenaWriteBarrier();

    /*
     * The msgbuf request_id is the fixed sentinel BRCMF_IOCTL_REQ_PKTID
     * (msgbuf.c:54,456), NOT hw->NextRequestId. hw->NextRequestId is retained
     * only as a monotonic counter for the logs.
     *
     * WIRE LENGTHS CORRECTED (0.70.0.0). brcmf_msgbuf_tx_ioctl() carries ONE
     * buffer length for both directions: output_buf_len = len and
     * input_buf_len = min(len, BRCMF_TX_IOCTL_MAX_MSG_SIZE) (msgbuf.c:496-501)
     * -- query and set take the identical path (brcmf_msgbuf_set_dcmd IS
     * query_dcmd, msgbuf.c:568-573), so the reference NEVER emits
     * input_buf_len == 0. This driver used to send its caller's split
     * lengths verbatim; GET_VERSION went out as input 0 / output 128, a
     * shape no reference-driven firmware has ever been shown. The wire now
     * carries the msgbuf semantics: len is the larger of the caller's two
     * lengths, input is len clamped to 1518, output is len.
     */
    {
        uint16_t wireLength =
            InputLength > OutputLength ? InputLength : OutputLength;
        uint16_t wireInput =
            wireLength < APPLE_BCM_WIFI_TX_IOCTL_MAX_MSG_SIZE
                ? wireLength
                : (uint16_t)APPLE_BCM_WIFI_TX_IOCTL_MAX_MSG_SIZE;

        AppleBcmWifiBuildIoctlRequest(&request, APPLE_BCM_WIFI_IOCTL_REQ_PKTID,
                                      hw->NextTransactionId, Command,
                                      hw->IoctlIova, wireInput, wireLength);
    }
    /* v47: the trans id that went out, so the record can be compared with
     * ioctl_cmplt_last_trans_id without re-deriving either. */
    Context->StartTelemetry.ioctl_trans_id_sent =
        (uint32_t)hw->NextTransactionId;
    /* Out-of-range sentinel: a completion must name the response buffer it
     * consumed before the copy-out below will touch the pool. */
    hw->IoctlRespLastBufferId = APPLE_BCM_WIFI_IOCTLRESP_BUFFER_COUNT;
    KeClearEvent(&hw->IoctlComplete);

    if (!AppleBcmWifiRingSubmit(
            Context,
            &hw->CommonRings[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT],
            &request, sizeof(request))) {
        InterlockedExchange(&hw->IoctlPending, 0);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "control submit ring is full; cannot issue command %u\n",
               Command);
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }

    /*
     * v48: the SUBMIT leg of the DMA-index pair, LATCHED ONCE at the first
     * IOCTL ever submitted -- which is GET_VERSION, the command the whole
     * stage-13 investigation rides on -- so however many commands follow,
     * the record keeps the baseline the timeout leg is compared against.
     * Taken AFTER the submit (index published, doorbell rung), so the H2D
     * write index field shows the exact value the firmware was invited to
     * consume.
     */
    if ((Context->StartTelemetry.dma_idx_state &
         APPLE_BCM_WIFI_DMA_IDX_SUBMIT_SAMPLED) == 0) {
        AppleBcmWifiSampleDmaIndexTriple(
            Context, &Context->StartTelemetry.dma_idx_h2d_ctl_widx_submit,
            &Context->StartTelemetry.dma_idx_d2h_ctl_ridx_submit,
            &Context->StartTelemetry.dma_idx_d2h_ctl_widx_submit,
            APPLE_BCM_WIFI_DMA_IDX_SUBMIT_SAMPLED,
            APPLE_BCM_WIFI_DMA_IDX_SUBMIT_H2D_W_OK,
            APPLE_BCM_WIFI_DMA_IDX_SUBMIT_D2H_R_OK,
            APPLE_BCM_WIFI_DMA_IDX_SUBMIT_D2H_W_OK);
    }

    /*
     * Bounded wait. If an interrupt has ever been observed, wait on the event
     * the DPC signals. If not -- which is the expected state on this platform
     * until MSI delivery is proven -- fall back to polling the completion ring
     * directly, and say so exactly once so a polled bring-up can never be
     * mistaken for a working interrupt path.
     */
    if (!hw->InterruptSeen && !hw->PolledFallbackActive) {
        hw->PolledFallbackActive = TRUE;
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "no interrupt has been observed on this device yet; the IOCTL "
               "channel is falling back to BOUNDED POLLING of the D2H "
               "control-complete ring. This is a bring-up aid, NOT working "
               "interrupt delivery: MSI is not yet active on this platform. "
               "Every completion serviced this way is polled\n");
    }

    {
        ULONG64 start100ns = KeQueryInterruptTime();
        BOOLEAN controlRingNudged = FALSE;

        waited = 0;
        while (waited < APPLE_BCM_WIFI_IOCTL_TIMEOUT_MS) {
            LARGE_INTEGER timeout;

            if (InterlockedCompareExchange(&hw->IoctlPending, 0, 0) == 0)
                break;
            timeout.QuadPart =
                -((LONGLONG)APPLE_BCM_WIFI_RING_POLL_INTERVAL_MS * 10 * 1000);
            (VOID)KeWaitForSingleObject(&hw->IoctlComplete, Executive,
                                        KernelMode, FALSE, &timeout);
            if (InterlockedCompareExchange(&hw->IoctlPending, 0, 0) == 0)
                break;
            /* EvtDeviceD0Exit is waiting for this holder: give the command up
             * now rather than make D0Exit sit out the rest of a 2 s wait. */
            if (AppleBcmWifiHwClosing(Context))
                break;
            waited = AppleBcmWifiElapsedMs(start100ns);
            if (!hw->InterruptSeen || waited >= 50u) {
                /* Polled service when MSI has not been seen, or as a bounded
                 * safety sweep if a single MSI was missed. Already under
                 * HwRundown: the Held form, so a D0Exit that starts mid-wait
                 * cannot make the nested acquire fail. */
                AppleBcmWifiHwServiceRingsHeld(Context);
            }
            if (!controlRingNudged && waited >= 100u) {
                controlRingNudged = TRUE;
                AppleBcmWifiNudgeControlRing(Context);
            }
        }
    }

    if (InterlockedCompareExchange(&hw->IoctlPending, 0, 0) != 0 &&
        AppleBcmWifiHwClosing(Context)) {
        /* Abandoned for D0Exit. No timeout sampling and no console dump:
         * both are device reads, and the device is about to leave D0.
         * Must exit via Exit so IoctlMutex is always released; leaking the
         * mutex wedges any subsequent WDI IOCTL across S4 resume and
         * deadlocks D0Exit's HwRundown drain on the PnP power thread. */
        InterlockedExchange(&hw->IoctlPending, 0);
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "command %u (transaction %u) abandoned after %lu ms: the "
               "device is leaving D0\n",
               Command, hw->NextTransactionId, waited);
        status = STATUS_POWER_STATE_INVALID;
        goto Exit;
    }

    if (InterlockedCompareExchange(&hw->IoctlPending, 0, 0) != 0) {
        InterlockedExchange(&hw->IoctlPending, 0);
        /*
         * MSGBUF INSTRUMENTATION (0.53.0.0). THE SAMPLE THAT ACTUALLY
         * DISCRIMINATES.
         *
         * The _after pair in AppleBcmWifiRingSubmitLocked() is taken
         * microseconds after the doorbell write, so it cannot possibly show a
         * completion that arrives milliseconds later -- it can only ever say
         * "the doorbell went out". This one is taken after the ENTIRE bounded
         * wait has expired, and it is an INDEPENDENT read of the device's D2H
         * write index: independent of AppleBcmWifiRingReadAvailable(), of
         * Ring->State, and of the ring geometry the drain path relies on.
         *
         * That independence is the point. If the device write index moved
         * here while service_rings_messages stayed 0, the firmware answered
         * and the host-side ring maths failed to see it -- a completely
         * different fault from a doorbell the firmware never saw, and one
         * that no amount of doorbell chasing would find.
         *
         * PASSIVE_LEVEL by construction: AppleBcmWifiHwIoctl() is documented
         * and asserted to be a PASSIVE-only path, which is what makes the
         * config-space window move underneath TcmRead16 legal here.
         */
        AppleBcmWifiMsgbufReceipt(Context,
                                  APPLE_BCM_WIFI_MSGBUF_TIMEOUT_SAMPLED);
        AppleBcmWifiSampleControlRings(
            Context, &Context->StartTelemetry.h2d_write_index_at_timeout,
            &Context->StartTelemetry.d2h_read_index_at_timeout,
            APPLE_BCM_WIFI_MSGBUF_TIMEOUT_H2D_HOST_OK,
            APPLE_BCM_WIFI_MSGBUF_TIMEOUT_H2D_DEV_OK,
            APPLE_BCM_WIFI_MSGBUF_TIMEOUT_D2H_HOST_OK,
            APPLE_BCM_WIFI_MSGBUF_TIMEOUT_D2H_DEV_OK);
        /*
         * v47: the SAME two device-owned indices again, as bare fields with
         * their own receipts, so the next record answers the two questions
         * this timeout hinges on without unpacking the v34 words:
         *
         *   h2d_ctl_dev_ridx_at_timeout  did the firmware CONSUME the
         *                                control submits? (0 with RIDX_OK =
         *                                consumed nothing: the doorbell/index
         *                                transport or deep sleep, not the
         *                                response path)
         *   d2h_ctl_dev_widx_at_timeout  did the firmware PRODUCE anything?
         *                                (moved with no drain messages =
         *                                host-side drain fault)
         */
        {
            PAPPLE_BCM_WIFI_RING d2hCtl =
                &hw->CommonRings[APPLE_BCM_WIFI_RING_D2H_CONTROL_COMPLETE];
            PAPPLE_BCM_WIFI_RING h2dCtl =
                &hw->CommonRings[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT];
            USHORT deviceIndex = 0;
            uint32_t timeoutState = APPLE_BCM_WIFI_GETVER_TIMEOUT_SAMPLED;

            if (d2hCtl->Live &&
                AppleBcmWifiRingIndexRead16(Context, d2hCtl->WriteIndexSlot,
                                            &deviceIndex)) {
                Context->StartTelemetry.d2h_ctl_dev_widx_at_timeout =
                    (uint32_t)deviceIndex;
                timeoutState |= APPLE_BCM_WIFI_GETVER_TIMEOUT_D2H_WIDX_OK;
            }
            deviceIndex = 0;
            if (h2dCtl->Live &&
                AppleBcmWifiRingIndexRead16(Context, h2dCtl->ReadIndexSlot,
                                            &deviceIndex)) {
                Context->StartTelemetry.h2d_ctl_dev_ridx_at_timeout =
                    (uint32_t)deviceIndex;
                timeoutState |= APPLE_BCM_WIFI_GETVER_TIMEOUT_H2D_RIDX_OK;
            }
            Context->StartTelemetry.getver_timeout_state = timeoutState;
        }
        /* v48: the timeout leg of the DMA-index before/after pair -- see
         * AppleBcmWifiSampleDmaIndexTriple(). Read against the SUBMIT leg,
         * these three say whether the firmware moved ANY control index in
         * the mode this boot actually ran. */
        AppleBcmWifiSampleDmaIndexTriple(
            Context, &Context->StartTelemetry.dma_idx_h2d_ctl_widx_timeout,
            &Context->StartTelemetry.dma_idx_d2h_ctl_ridx_timeout,
            &Context->StartTelemetry.dma_idx_d2h_ctl_widx_timeout,
            APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_SAMPLED,
            APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_H2D_W_OK,
            APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_D2H_R_OK,
            APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_D2H_W_OK);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "command %u (issue %lu, transaction %u) did not complete "
               "within %lu ms (waited %lu ms). interrupts-claimed=%ld "
               "spurious=%ld dpcs=%ld interrupt-seen=%d\n",
               Command, hw->NextRequestId, hw->NextTransactionId,
               APPLE_BCM_WIFI_IOCTL_TIMEOUT_MS, waited, hw->InterruptsClaimed,
               hw->InterruptsSpurious, hw->DpcRuns, hw->InterruptSeen);
        {
            ULONG cmdSts = 0xffffffffu;
            ULONG pmCap = 0;
            ULONG pmcsr = 0xffffffffu;
            ULONG pcieCap = 0;
            ULONG devCtl = 0xffffffffu;
            ULONG linkCtl = 0xffffffffu;
            ULONG devCtl2 = 0xffffffffu;
            ULONG subsys = 0xffffffffu;
            ULONG clkCtl = 0xffffffffu;
            ULONG pwrCtl = 0xffffffffu;
            ULONG mbInt = 0xffffffffu;
            ULONG mbMask = 0xffffffffu;
            ULONG trapAddr = 0u;
            ULONG consecTimeouts;
            char hdr[480];

            (VOID)AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &cmdSts);
            (VOID)AppleBcmWifiConfigRead32(
                Context, APPLE_BCM_WIFI_PCI_CFG_SUBSYSTEM_CONTROL, &subsys);
            if (NT_SUCCESS(AppleBcmWifiHwFindPciCapability(
                    Context, APPLE_BCM_WIFI_PCI_CAP_ID_POWER_MANAGEMENT,
                    &pmCap))) {
                (VOID)AppleBcmWifiConfigRead32(Context, pmCap + 4u, &pmcsr);
            }
            if (NT_SUCCESS(AppleBcmWifiHwFindPciCapability(
                    Context, 0x10u /* PCI_CAPABILITY_ID_PCI_EXPRESS */,
                    &pcieCap))) {
                (VOID)AppleBcmWifiConfigRead32(Context, pcieCap + 0x08u, &devCtl);
                (VOID)AppleBcmWifiConfigRead32(Context, pcieCap + 0x10u, &linkCtl);
                (VOID)AppleBcmWifiConfigRead32(Context, pcieCap + 0x28u, &devCtl2);
            }
            (VOID)Pcie2Read32(Context, APPLE_BCM_WIFI_PCIE2_CLK_CTL, &clkCtl);
            (VOID)Pcie2Read32(Context, APPLE_BCM_WIFI_PCIE2_PWR_CTL, &pwrCtl);
            (VOID)Pcie2Read32(Context, hw->Reg.MailboxInt, &mbInt);
            (VOID)Pcie2Read32(Context, hw->Reg.MailboxMask, &mbMask);
            if (hw->SharedAddress != 0u) {
                (VOID)TcmRead32(Context, hw->SharedAddress + 4u, &trapAddr);
            }
            consecTimeouts = (ULONG)InterlockedIncrement(
                &Context->ConsecutiveIoctlTimeouts);
            hdr[0] = '\0';
            (VOID)RtlStringCbPrintfA(
                hdr, sizeof(hdr),
                "gen=%lu cmd=%u txid=%u waited=%lu ridx=%lu widx=%lu "
                "d2h_w=%lu cmdsts=0x%08lx pmcsr=0x%08lx subsys=0x%08lx "
                "clk=0x%08lx pwr=0x%08lx devctl=0x%08lx linkctl=0x%08lx "
                "devctl2=0x%08lx mbint=0x%08lx mbmask=0x%08lx "
                "irq=%ld spur=%ld dpc=%ld reattach=%u try=%lu trap=0x%08lx\n",
                (ULONG)Context->StartTelemetry.start_generation,
                (UINT)Command, (UINT)hw->NextTransactionId, waited,
                (ULONG)Context->StartTelemetry.h2d_ctl_dev_ridx_at_timeout,
                (ULONG)Context->StartTelemetry.dma_idx_h2d_ctl_widx_timeout,
                (ULONG)Context->StartTelemetry.d2h_ctl_dev_widx_at_timeout,
                cmdSts, pmcsr, subsys, clkCtl, pwrCtl, devCtl, linkCtl, devCtl2,
                mbInt, mbMask, hw->InterruptsClaimed, hw->InterruptsSpurious,
                hw->DpcRuns, Context->InPlaceReattachPending ? 1u : 0u,
                Context->ReattachAttempt, trapAddr);
            AppleBcmWifiDumpFirmwareConsoleEx(Context, hdr);
            if (!Context->SyntheticDevice && Context->FirmwareReady &&
                !Context->InPlaceReattachPending &&
                !AppleBcmWifiHwClosing(Context) &&
                (trapAddr != 0u || consecTimeouts >= 2u)) {
                AppleBcmWifiScheduleRuntimeRecovery(Context, trapAddr);
            }
        }
        status = STATUS_IO_TIMEOUT;
        goto Exit;
    }

    InterlockedExchange(&Context->ConsecutiveIoctlTimeouts, 0);

    if (ResponseLength != NULL)
        *ResponseLength = hw->IoctlResponseLength;
    if (hw->IoctlStatus != 0) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "command %u returned firmware status %u\n", Command,
               hw->IoctlStatus);
        status = STATUS_DEVICE_DATA_ERROR;
    }
    /*
     * Copy the response out of the POOL BUFFER the completion named
     * (0.70.0.0) -- the reference's brcmf_msgbuf_get_pktid(ioctl_resp_pktid)
     * lookup (msgbuf.c:551-554). The response no longer lands in the request
     * buffer; a completion that names no in-range buffer is refused by name
     * and the caller sees zero bytes rather than a copy from the wrong
     * memory.
     */
    if (Output != NULL && OutputLength != 0 && hw->IoctlResponseLength != 0) {
        ULONG bufferId = hw->IoctlRespLastBufferId;
        ULONG copy = hw->IoctlResponseLength < OutputLength
                         ? hw->IoctlResponseLength
                         : OutputLength;

        if (bufferId < APPLE_BCM_WIFI_IOCTLRESP_BUFFER_COUNT) {
            AppleBcmDartArenaReadBarrier();
            RtlCopyMemory(Output,
                          hw->IoctlRespPoolVirtual +
                              (SIZE_T)bufferId *
                                  APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE,
                          copy);
        } else {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "command %u completion names response buffer %lu, outside "
                   "the %u-entry pool; reporting an empty response rather "
                   "than copying from the wrong buffer\n",
                   Command, bufferId, APPLE_BCM_WIFI_IOCTLRESP_BUFFER_COUNT);
            if (ResponseLength != NULL)
                *ResponseLength = 0;
        }
    }

    /* Return the CONSUMED response buffer to the firmware, the reference's
     * refill after every IOCTL completion (msgbuf.c:909-911). Only the
     * buffer the completion named is reposted -- the others are still
     * posted and must not be double-posted. */
    if (hw->IoctlRespLastBufferId < APPLE_BCM_WIFI_IOCTLRESP_BUFFER_COUNT) {
        if (AppleBcmWifiPostControlBuffer(
                Context, APPLE_BCM_WIFI_MSG_IOCTLRESP_BUF_POST,
                hw->IoctlRespLastBufferId,
                hw->IoctlRespPoolIova +
                    (uint64_t)hw->IoctlRespLastBufferId *
                        APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE,
                (uint16_t)APPLE_BCM_WIFI_IOCTL_BUFFER_SIZE)) {
            (VOID)InterlockedIncrement(
                (volatile LONG *)&Context->StartTelemetry.ioctlresp_reposted);
        }
    }
Exit:
    KeReleaseMutex(&hw->IoctlMutex, FALSE);
    return status;
}

NTSTATUS
AppleBcmWifiHwQueryFirmwareVersion(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                   char *Version, ULONG VersionSize)
{
    /*
     * FOUR BYTES, NOT 128 (0.70.0.0). The reference issues GET_VERSION as
     * brcmf_fil_cmd_int_get(ifp, BRCMF_C_GET_VERSION, &io_type)
     * (cfg80211.c:8587-8592): one little-endian u32, so the wire carries
     * input_buf_len == output_buf_len == 4 (msgbuf.c:496-501). Asking for
     * 128 was harmless in principle but made the very first command a shape
     * no reference-driven firmware has been shown; the frontier command is
     * now byte-identical to the reference's.
     */
    UCHAR response[sizeof(ULONG)];
    uint16_t responseLength = 0;
    NTSTATUS status;

    RtlZeroMemory(response, sizeof(response));
    status = AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_GET_VERSION, NULL, 0,
                                 response, sizeof(response), &responseLength);
    if (!NT_SUCCESS(status)) {
        /*
         * ==================================================================
         * THE HONEST FAILURE. A DEAD TRANSPORT MUST NOT PRESENT AS OK.
         * (0.72.0.0)
         * ==================================================================
         *
         * MEASURED on 0.70's runtime enable: the devnode read CM_PROB_NONE
         * -- "working properly" -- while this very record carried
         * get_version_status 0xC00000B5. A Wi-Fi adapter whose first and
         * only control command timed out has no working transport; a
         * devnode that says OK over that is a lie the next investigation
         * pays for.
         *
         * THE RETURN PATH WAS AUDITED AND IS NOT ENOUGH ON ITS OWN. This
         * status propagates: AppleBcmWifiStartInterruptDependentPhase()
         * returns it, EvtDeviceD0EntryPostInterruptsEnabled() returns it,
         * and the framework's PowerD0StartingConnectInterrupt state checks
         * the callback's status and transitions to
         * WdfDevStatePowerInitialConnectInterruptFailed (WDF
         * powerstatemachine.cpp) -- so the power-up SHOULD fail the start.
         * The 0.70 record shows the devnode ending at CM_PROB_NONE anyway,
         * so the failure is ALSO reported through the one channel PnP
         * cannot reinterpret: WdfDeviceSetFailed(). NoRestart, not
         * AttemptRestart -- a restart would re-run a full download plus
         * this timeout and land in the same place; failing closed once,
         * with the record flushed, is the fail-closed doctrine every other
         * gate in this driver follows.
         *
         * Order matters: stamp the verdict, FLUSH it, then report the
         * failure -- the publish must not race whatever teardown the
         * report triggers.
         *
         * Scoped to the TIMEOUT verdict (the transport never answered).
         * A firmware that ANSWERED with an error status keeps the plain
         * propagation path: the transport works, and the caller decides.
         */
        uint32_t action = APPLE_BCM_WIFI_GETVER_FAIL_RECORDED;
        BOOLEAN markFailed =
            (BOOLEAN)(status == STATUS_IO_TIMEOUT &&
                      !Context->SuppressGetVerSetFailed);

        Context->StartTelemetry.start_disposition =
            status == STATUS_IO_TIMEOUT
                ? APPLE_BCM_WIFI_START_DISPOSITION_GETVER_TIMEOUT
                : APPLE_BCM_WIFI_START_DISPOSITION_GETVER_FAILED;
        Context->StartTelemetry.start_disposition_status = (int32_t)status;
        if (markFailed) {
            if (Context->Device != NULL)
                action |= APPLE_BCM_WIFI_GETVER_FAIL_MARKED_FAILED;
            else
                action |= APPLE_BCM_WIFI_GETVER_FAIL_NO_DEVICE_HANDLE;
        }
        Context->StartTelemetry.getver_fail_action = action;
        AppleBcmWifiHwPublishTelemetryAtSite(
            Context, APPLE_BCM_WIFI_PUBLISH_SITE_GETVER_VERDICT, TRUE);
        if (markFailed && Context->Device != NULL) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "GET_VERSION timed out (0x%08lx): the msgbuf transport "
                   "never answered its first command. Reporting the device "
                   "FAILED (no restart) so the devnode ends with a problem "
                   "code instead of a misleading \"working properly\"\n",
                   status);
            WdfDeviceSetFailed(Context->Device, WdfDeviceFailedNoRestart);
        }
        return status;
    }

    /*
     * ==================================================================
     * CORRECTED 0.32.0.0: BRCMF_C_GET_VERSION RETURNS AN INTEGER, NOT A
     * VERSION STRING, AND THE INTEGER IS LOAD-BEARING.
     * ==================================================================
     *
     * This function copied the reply out as a NUL-terminated string and
     * logged it as "firmware version: %s". brcmfmac does neither. It reads
     * this command as an s32:
     *
     *     err = brcmf_fil_cmd_int_get(ifp, BRCMF_C_GET_VERSION, &io_type);
     *     cfg->d11inf.io_type = (u8)io_type;
     *     brcmu_d11_attach(&cfg->d11inf);        (cfg80211.c:8587-8593)
     *
     * -- it is the D11 CHANSPEC IO TYPE, and it selects which of the two
     * mutually incompatible chanspec encodings the firmware speaks
     * (brcmu_d11_attach(), brcmutil/d11.c). The human-readable version string
     * is a different thing entirely: the "ver" IOVAR (common.c:362-364),
     * which this driver does not yet read.
     *
     * So the old log line printed the first bytes of a little-endian integer
     * as text, and the one value that decides how every channel this device
     * reports must be interpreted was thrown away. Nothing downstream noticed
     * because nothing downstream existed until the chanspec decoder.
     */
    if (responseLength >= sizeof(ULONG)) {
        Context->Hardware.IoType = (ULONG)response[0] |
                                   ((ULONG)response[1] << 8) |
                                   ((ULONG)response[2] << 16) |
                                   ((ULONG)response[3] << 24);
    } else {
        Context->Hardware.IoType = 0;
    }
    Context->StartTelemetry.firmware_io_type =
        (uint32_t)Context->Hardware.IoType;

    if (Version != NULL && VersionSize != 0) {
        /* Kept so the caller's buffer is always defined, but it is now
         * explicitly the DECIMAL io type rather than a pretend string. */
        ULONG value = Context->Hardware.IoType;
        ULONG index = 0;
        char digits[16];
        ULONG count = 0;

        if (value == 0) {
            digits[count++] = '0';
        } else {
            while (value != 0 && count < sizeof(digits)) {
                digits[count++] = (char)('0' + (value % 10u));
                value /= 10u;
            }
        }
        while (count != 0 && index + 1u < VersionSize)
            Version[index++] = digits[--count];
        Version[index] = '\0';
    }

    HW_LOG(DPFLTR_INFO_LEVEL,
           "firmware answered GET_VERSION with %u byte(s): D11 io type %lu "
           "(%s chanspec encoding)\n",
           responseLength, Context->Hardware.IoType,
           Context->Hardware.IoType == APPLE_BCM_WIFI_D11N_IOTYPE ? "D11N"
                                                                  : "D11AC");
    HW_LOG(DPFLTR_INFO_LEVEL,
           "firmware answered GET_VERSION with %u byte(s)\n", responseLength);
    /* The transport is proven end to end: command in, matching completion
     * out. This is the disposition a healthy devnode ends on. */
    Context->StartTelemetry.start_disposition =
        APPLE_BCM_WIFI_START_DISPOSITION_TRANSPORT_ALIVE;
    Context->StartTelemetry.start_disposition_status = (int32_t)STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * Firmware interface-version negotiation and radio-capability measurement
 * (0.74.0.0). Both are one-time PASSIVE_LEVEL query passes over the proven
 * transport, ported from brcmf_feat_attach()'s version block
 * (feature.c:340-408) and brcmf_setup_wiphybands() (cfg80211.c:7474-7560).
 * ========================================================================== */

/*
 * One named-iovar GET, framed exactly as brcmf_fil_iovar_data_get frames it:
 * the input is the NUL-terminated name followed by OutputLength bytes of
 * (zeroed) value space -- the reference always sends the value buffer as
 * part of the request (fwil.c:brcmf_fil_iovar_data_get) -- and the response
 * is the bare value. The scratch frame must therefore hold nameLength +
 * OutputLength; the one very large GET ("chanspecs") builds its own buffer.
 *
 * Sized at 128 (0.85.0.0): the previous 48-byte frame was fine for the 4-16
 * byte version/mode probes but silently rejected the "event_msgs" GET with
 * STATUS_INVALID_PARAMETER -- name(11) + a 64-byte firmware event mask is 75,
 * over the cap -- so the read-modify-write event activation never issued its
 * ioctl at all (event_mask_get_len read back 0). 128 covers a 16-byte name
 * plus the full 64-byte mask with room to spare.
 */
static NTSTATUS
AppleBcmWifiHwIovarGet(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, const char *Name,
                       void *Output, uint16_t OutputLength,
                       uint16_t *ResponseLength)
{
    UCHAR request[128];
    size_t nameLength = strlen(Name) + 1u;

    if (nameLength + OutputLength > sizeof(request))
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(request, sizeof(request));
    RtlCopyMemory(request, Name, nameLength);
    return AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_GET_VAR, request,
                               (uint16_t)(nameLength + OutputLength), Output,
                               OutputLength, ResponseLength);
}

/*
 * CLM regulatory-blob download -- a direct port of brcmf_c_download_blob /
 * brcmf_c_download (common.c:103-176). The BCM4388 firmware carries NO built-in
 * regulatory table: tokara.clmb IS the Country-Locale Matrix, so until it is
 * pushed to the chip the "chanspecs" iovar returns an EMPTY channel list
 * (SUCCESS, count 0) and WlanSvc surfaces no Wi-Fi interface. Each chunk is one
 * C_SET_VAR of "clmload\0" + struct brcmf_dload_data_le { le16 flag; le16
 * dload_type; le32 len; le32 crc; } + up to MAX_CHUNK_LEN payload bytes; the
 * version-handler bits and the DL_BEGIN/DL_END framing are exactly the
 * reference's (fwil_types.h:194-203, 1425-1431). Sent through
 * AppleBcmWifiHwIoctl directly because the iovar-op path caps its payload well
 * below one chunk. Records the firmware's clmload_status read-back.
 */
#define APPLE_BCM_WIFI_DL_TYPE_CLM          2u
#define APPLE_BCM_WIFI_DL_BEGIN             0x0002u
#define APPLE_BCM_WIFI_DL_END               0x0004u
#define APPLE_BCM_WIFI_DLOAD_HANDLER_VER    1u
#define APPLE_BCM_WIFI_DLOAD_FLAG_VER_SHIFT 12u
#define APPLE_BCM_WIFI_CLM_CHUNK_LEN        1400u

NTSTATUS
AppleBcmWifiHwDownloadBlob(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                           const char *LoadVar, const char *StatusVar,
                           const UCHAR *Data, uint32_t Length,
                           uint32_t *BytesPushed, uint32_t *FwStatusOut)
{
    UCHAR *request;
    size_t nameLen;
    uint32_t offset = 0;
    NTSTATUS status = STATUS_SUCCESS;

    if (BytesPushed != NULL)
        *BytesPushed = 0;
    if (FwStatusOut != NULL)
        *FwStatusOut = 0xffffffffu;
    if (LoadVar == NULL || Data == NULL || Length == 0)
        return STATUS_INVALID_PARAMETER;

    nameLen = strlen(LoadVar) + 1u;
    if (nameLen > 32u)
        return STATUS_INVALID_PARAMETER;

    request = (UCHAR *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, nameLen + 12u + APPLE_BCM_WIFI_CLM_CHUNK_LEN,
        APPLE_BCM_WIFI_POOL_TAG);
    if (request == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    while (offset < Length) {
        uint32_t chunk = Length - offset;
        uint16_t flag = (uint16_t)((uint16_t)APPLE_BCM_WIFI_DLOAD_HANDLER_VER
                                   << APPLE_BCM_WIFI_DLOAD_FLAG_VER_SHIFT);
        UCHAR *header = request + nameLen;

        if (chunk > APPLE_BCM_WIFI_CLM_CHUNK_LEN)
            chunk = APPLE_BCM_WIFI_CLM_CHUNK_LEN;
        if (offset == 0)
            flag |= APPLE_BCM_WIFI_DL_BEGIN;
        if (offset + chunk == Length)
            flag |= APPLE_BCM_WIFI_DL_END;

        RtlZeroMemory(request, nameLen + 12u);
        RtlCopyMemory(request, LoadVar, nameLen);
        header[0] = (UCHAR)(flag & 0xffu);
        header[1] = (UCHAR)((flag >> 8) & 0xffu);
        header[2] = (UCHAR)(APPLE_BCM_WIFI_DL_TYPE_CLM & 0xffu);
        header[3] = 0;
        header[4] = (UCHAR)(chunk & 0xffu);
        header[5] = (UCHAR)((chunk >> 8) & 0xffu);
        header[6] = (UCHAR)((chunk >> 16) & 0xffu);
        header[7] = (UCHAR)((chunk >> 24) & 0xffu);
        header[8] = 0;
        header[9] = 0;
        header[10] = 0;
        header[11] = 0;
        RtlCopyMemory(header + 12u, Data + offset, chunk);

        status = AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_SET_VAR, request,
                                     (uint16_t)(nameLen + 12u + chunk), NULL, 0,
                                     NULL);
        if (!NT_SUCCESS(status))
            break;
        offset += chunk;
    }
    ExFreePoolWithTag(request, APPLE_BCM_WIFI_POOL_TAG);
    if (BytesPushed != NULL)
        *BytesPushed = offset;

    if (StatusVar != NULL) {
        UCHAR reply[4];
        uint16_t responseLength = 0;

        RtlZeroMemory(reply, sizeof(reply));
        if (NT_SUCCESS(AppleBcmWifiHwIovarGet(Context, StatusVar, reply,
                                              sizeof(reply), &responseLength)) &&
            responseLength >= 4u) {
            uint32_t fwSt = (uint32_t)reply[0] | ((uint32_t)reply[1] << 8) |
                            ((uint32_t)reply[2] << 16) |
                            ((uint32_t)reply[3] << 24);
            if (FwStatusOut != NULL)
                *FwStatusOut = fwSt;
        }
    }
    return status;
}

NTSTATUS
AppleBcmWifiHwDownloadClm(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                          const UCHAR *Data, uint32_t Length,
                          uint32_t *BytesPushed)
{
    uint32_t fwStatus = 0;
    NTSTATUS status = AppleBcmWifiHwDownloadBlob(
        Context, "clmload", "clmload_status", Data, Length, BytesPushed,
        &fwStatus);

    if (fwStatus != 0xffffffffu)
        Context->StartTelemetry.clm_fw_status = fwStatus;
    return status;
}

NTSTATUS
AppleBcmWifiHwGetCountry(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                         struct apple_bcm_wifi_country *Out)
{
    UCHAR reply[APPLE_BCM_WIFI_COUNTRY_WIRE_BYTES];
    uint16_t responseLength = 0;
    NTSTATUS status;

    if (Context == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Context->Hardware.HostReady)
        return STATUS_DEVICE_NOT_READY;

    RtlZeroMemory(reply, sizeof(reply));
    status = AppleBcmWifiHwIovarGet(Context, "country", reply,
                                    (uint16_t)sizeof(reply), &responseLength);
    if (!NT_SUCCESS(status))
        return status;
    if (!AppleBcmWifiParseCountryReply(reply, (size_t)responseLength, Out))
        return STATUS_DEVICE_PROTOCOL_ERROR;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmWifiHwSetCountry(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                         const char Alpha2[2])
{
    struct apple_bcm_wifi_country current;
    struct apple_bcm_wifi_iovar_op op;
    NTSTATUS status;
    int32_t appliedRev = 0;

    if (Context == NULL || !AppleWifiCountryIsValid(Alpha2))
        return STATUS_INVALID_PARAMETER;
    if (!Context->Hardware.HostReady)
        return STATUS_DEVICE_NOT_READY;

    /* Match brcmf_cfg80211_update_country(): GET first and skip redundant SET
     * when firmware is already operating under this ISO-3166 alpha-2 code. */
    RtlZeroMemory(&current, sizeof(current));
    if (NT_SUCCESS(AppleBcmWifiHwGetCountry(Context, &current))) {
        if (current.country_abbrev[0] == Alpha2[0] &&
            current.country_abbrev[1] == Alpha2[1] &&
            current.ccode[0] == Alpha2[0] && current.ccode[1] == Alpha2[1]) {
            Context->ActiveCountry[0] = Alpha2[0];
            Context->ActiveCountry[1] = Alpha2[1];
            Context->ActiveCountryValid = TRUE;
            Context->ActiveCountryRev = current.rev;
            HW_LOG(DPFLTR_INFO_LEVEL,
                   "country %c%c already active in firmware (%.3s rev %ld)\n",
                   Alpha2[0], Alpha2[1], current.ccode, (long)current.rev);
            return STATUS_SUCCESS;
        }
    }

    /* Every Apple Silicon DTS sets brcm,ccode-map-trivial (ISO-3166 alpha-2
     * with rev=0). If a board's CLM blob rejects rev=0 for a specific country,
     * fall back once to rev=-1 so firmware picks its default table revision. */
    if (!AppleBcmWifiBuildCountrySetOp(&op, Alpha2, 0))
        return STATUS_INVALID_PARAMETER;
    status = AppleBcmWifiHwIoctl(Context, op.command, op.payload,
                                 op.payload_length, NULL, 0, NULL);
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_INFO_LEVEL,
               "country %c%c rev=0 rejected (0x%08lx); retrying with rev=-1\n",
               Alpha2[0], Alpha2[1], (ULONG)status);
        appliedRev = -1;
        if (!AppleBcmWifiBuildCountrySetOp(&op, Alpha2, -1))
            return STATUS_INVALID_PARAMETER;
        status = AppleBcmWifiHwIoctl(Context, op.command, op.payload,
                                     op.payload_length, NULL, 0, NULL);
    }
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "firmware rejected country %c%c (0x%08lx); keeping existing "
               "regulatory domain\n",
               Alpha2[0], Alpha2[1], (ULONG)status);
        return status;
    }

    Context->ActiveCountry[0] = Alpha2[0];
    Context->ActiveCountry[1] = Alpha2[1];
    Context->ActiveCountryValid = TRUE;
    Context->ActiveCountryRev = appliedRev;
    if (NT_SUCCESS(AppleBcmWifiHwGetCountry(Context, &current))) {
        Context->ActiveCountryRev = current.rev;
        HW_LOG(DPFLTR_INFO_LEVEL,
               "country %c%c active in firmware (abbrev=%.3s ccode=%.3s rev=%ld)\n",
               Alpha2[0], Alpha2[1], current.country_abbrev, current.ccode,
               (long)current.rev);
    } else {
        HW_LOG(DPFLTR_INFO_LEVEL, "country %c%c set in firmware (rev=%ld)\n",
               Alpha2[0], Alpha2[1], (long)appliedRev);
    }
    return STATUS_SUCCESS;
}

/*
 * Activate firmware events at the CORRECT wcc mask length (0.85.0.0 fixed the
 * GET buffer cap; 0.86.0.0 fixes the LENGTH). This Apple part is "wcc": its
 * num_event_codes is BRCMF_WCC_E_LAST=213, so the event mask is
 * DIV_ROUND_UP(213,8)=27 bytes -- exactly APPLE_BCM_WIFI_EVENT_MASK_BYTES, and
 * exactly what mainline brcmfmac programs on this chip under Linux. 0.85 asked
 * for 64, which a firmware that validates the mask length rejects outright
 * (STATUS_DEVICE_DATA_ERROR collapses every distinct bcmerror into one code, so
 * v55 records the RAW firmware status of each ioctl instead).
 *
 * The sequence mirrors brcmf_fweh_init_events (fweh.c:441-494): GET the current
 * mask, OR our events (incl. BRCMF_E_IF) in, write it back at the firmware's
 * reported length. The plain "event_msgs" path is used when the "event_msgs_ext"
 * probe did NOT land (this firmware: EVENT_MSGS_EXT absent, so plain is the
 * reference path). Should plain still be refused, the ext struct framing
 * (brcmf_eventmsgs_ext_le: ver=1, command=EVENTMSGS_SET_MASK, len=27, then the
 * 27-byte mask) is attempted as a fallback and its firmware status recorded.
 * Without ESCAN_RESULT/LINK enabled the chip emits no scan-result or link
 * events, so scans return nothing.
 */
#define APPLE_BCM_WIFI_EVENTMSGS_VER      1u
#define APPLE_BCM_WIFI_EVENTMSGS_SET_MASK 3u
NTSTATUS
AppleBcmWifiHwActivateEvents(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    static const char kName[] = "event_msgs";      /* sizeof includes the NUL */
    static const char kExtName[] = "event_msgs_ext";
    static const uint8_t kEvents[] = {
        (uint8_t)APPLE_BCM_WIFI_EVENT_SET_SSID,
        (uint8_t)APPLE_BCM_WIFI_EVENT_DEAUTH,
        (uint8_t)APPLE_BCM_WIFI_EVENT_DEAUTH_IND,
        (uint8_t)APPLE_BCM_WIFI_EVENT_DISASSOC_IND,
        (uint8_t)APPLE_BCM_WIFI_EVENT_LINK,
        (uint8_t)APPLE_BCM_WIFI_EVENT_MIC_ERROR,
        (uint8_t)APPLE_BCM_WIFI_EVENT_ROAM,
        (uint8_t)APPLE_BCM_WIFI_EVENT_IF,
        (uint8_t)APPLE_BCM_WIFI_EVENT_ESCAN_RESULT,
    };
    const uint16_t wantLen = APPLE_BCM_WIFI_EVENT_MASK_BYTES; /* 27 (wcc) */
    UCHAR mask[64];
    UCHAR request[sizeof(kExtName) + 4u + sizeof(mask)];
    uint16_t maskLen = 0;
    NTSTATUS status;
    size_t i;

    /* GET the firmware's current mask (plain framing, 27 bytes). */
    RtlZeroMemory(mask, sizeof(mask));
    status = AppleBcmWifiHwIovarGet(Context, kName, mask, wantLen, &maskLen);
    Context->StartTelemetry.event_mask_get_status = (int32_t)status;
    Context->StartTelemetry.event_mask_get_len = maskLen;
    Context->StartTelemetry.event_get_fw_status = hw->IoctlStatus;

    /*
     * BCM4378 reports a 38-byte event_msgs mask (larger than BCM4388's 27-byte
     * wcc mask). If the firmware reported a larger mask that fits in our
     * buffer, re-GET at that exact length so all bits are preserved and the
     * SET uses the exact size the firmware expects.
     */
    if (NT_SUCCESS(status) && maskLen > wantLen && maskLen <= sizeof(mask)) {
        uint16_t fullLen = 0;

        RtlZeroMemory(mask, sizeof(mask));
        status = AppleBcmWifiHwIovarGet(Context, kName, mask, maskLen, &fullLen);
        if (NT_SUCCESS(status) && fullLen > 0 && fullLen <= sizeof(mask))
            maskLen = fullLen;
    }

    /*
     * If the GET failed, the firmware never told us its default mask; start from
     * an all-zero 27-byte mask (the reference's activate_events path does exactly
     * this -- it never GETs first). Clamp a bogus length back to wantLen.
     */
    if (!NT_SUCCESS(status) || maskLen == 0 || maskLen > sizeof(mask)) {
        RtlZeroMemory(mask, sizeof(mask));
        maskLen = wantLen;
    }

    for (i = 0; i < RTL_NUMBER_OF(kEvents); i++) {
        uint8_t code = kEvents[i];
        if ((size_t)(code / 8u) < maskLen)
            mask[code / 8u] = (uint8_t)(mask[code / 8u] | (1u << (code % 8u)));
    }

    /* Plain "event_msgs" SET at the firmware's length. */
    RtlZeroMemory(request, sizeof(request));
    RtlCopyMemory(request, kName, sizeof(kName)); /* "event_msgs\0" */
    RtlCopyMemory(request + sizeof(kName), mask, maskLen);
    status = AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_SET_VAR, request,
                                 (uint16_t)(sizeof(kName) + maskLen), NULL, 0,
                                 NULL);
    Context->StartTelemetry.event_mask_status = (int32_t)status;
    Context->StartTelemetry.event_set_fw_status = hw->IoctlStatus;
    if (NT_SUCCESS(status)) {
        Context->StartTelemetry.event_mask_form = APPLE_BCM_WIFI_EVENT_MASK_PLAIN;
        Context->StartTelemetry.event_path = APPLE_BCM_WIFI_EVENT_MASK_PLAIN;
        return status;
    }

    /*
     * Plain refused. Try the ext struct framing (brcmf_eventmsgs_ext_le) as a
     * fallback, even though the feature probe read it absent -- the probe is a
     * 4-byte int GET and some firmwares answer the SET while refusing that GET.
     * Layout: ver, command, len, maxgetsize, then the 27-byte mask.
     */
    RtlZeroMemory(request, sizeof(request));
    RtlCopyMemory(request, kExtName, sizeof(kExtName)); /* "event_msgs_ext\0" */
    {
        UCHAR *ext = request + sizeof(kExtName);
        ext[0] = (UCHAR)APPLE_BCM_WIFI_EVENTMSGS_VER;
        ext[1] = (UCHAR)APPLE_BCM_WIFI_EVENTMSGS_SET_MASK;
        ext[2] = (UCHAR)maskLen;
        ext[3] = (UCHAR)maskLen; /* maxgetsize */
        RtlCopyMemory(ext + 4u, mask, maskLen);
        status = AppleBcmWifiHwIoctl(
            Context, APPLE_BCM_WIFI_C_SET_VAR, request,
            (uint16_t)(sizeof(kExtName) + 4u + maskLen), NULL, 0, NULL);
    }
    Context->StartTelemetry.event_ext_fw_status = hw->IoctlStatus;
    if (NT_SUCCESS(status)) {
        Context->StartTelemetry.event_mask_status = (int32_t)status;
        Context->StartTelemetry.event_mask_form = APPLE_BCM_WIFI_EVENT_MASK_EXT;
        Context->StartTelemetry.event_path = APPLE_BCM_WIFI_EVENT_MASK_EXT;
    }
    return status;
}

static uint16_t
AppleBcmWifiReadLe16(const UCHAR *Buffer)
{
    return (uint16_t)((uint16_t)Buffer[0] | ((uint16_t)Buffer[1] << 8));
}

VOID
AppleBcmWifiHwNegotiateProtocolVersions(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    uint32_t state = APPLE_BCM_WIFI_PROTO_NEG_ATTEMPTED;
    UCHAR reply[16];
    uint16_t responseLength;
    NTSTATUS status;

    /* The defaults ARE the reference's defaults: join v0 unless something
     * says v1 (feature.c:368-370), scan v1 when "scan_ver" is absent
     * (feature.c:398-400), plain "event_msgs" unless the ext probe lands. */
    hw->JoinVersion = 0;
    hw->ScanVersion = 1;
    hw->WlcVersionMajor = 0;
    hw->WlcVersionMinor = 0;
    hw->EventMsgsExtSupported = FALSE;

    /*
     * "join_ver": struct brcmf_join_version_le { __le16 version; __le16
     * length; __le16 join_ver_major; u8 pad[2]; } (fwil_types.h:1064-1071).
     * Its major picks the join struct shape directly (feature.c:363-366).
     */
    responseLength = 0;
    RtlZeroMemory(reply, sizeof(reply));
    status = AppleBcmWifiHwIovarGet(Context, "join_ver", reply, 8u,
                                    &responseLength);
    if (NT_SUCCESS(status) && responseLength >= 6u) {
        hw->JoinVersion = AppleBcmWifiReadLe16(reply + 4);
        state |= APPLE_BCM_WIFI_PROTO_NEG_JOIN_VER_OK;
    } else {
        /*
         * No "join_ver" iovar: "wlc_ver" decides. struct
         * brcmf_wlc_version_le is 16 bytes with wlc_ver_major at +12 and
         * wlc_ver_minor at +14 (fwil_types.h:1048-1059). The branch rule is
         * feature.c:26-35,368-386: majors 14.2/14.4 exactly, 16.1+, or
         * >= 17 mean the v1 join struct.
         */
        responseLength = 0;
        RtlZeroMemory(reply, sizeof(reply));
        status = AppleBcmWifiHwIovarGet(Context, "wlc_ver", reply, 16u,
                                        &responseLength);
        if (NT_SUCCESS(status) && responseLength >= 16u) {
            uint16_t major = AppleBcmWifiReadLe16(reply + 12);
            uint16_t minor = AppleBcmWifiReadLe16(reply + 14);

            hw->WlcVersionMajor = major;
            hw->WlcVersionMinor = minor;
            state |= APPLE_BCM_WIFI_PROTO_NEG_WLC_VER_OK |
                     APPLE_BCM_WIFI_PROTO_NEG_JOIN_FROM_WLC;
            if ((major == 14u && (minor == 2u || minor == 4u)) ||
                (major == 16u && minor >= 1u) || major >= 17u)
                hw->JoinVersion = 1;
        }
    }
    if (hw->JoinVersion > 1u) {
        /* Stored raw; the builders refuse it at use, the same refusal
         * join_param.c:264-288 makes at setup. Say so NOW, once, because
         * the symptom later is "every connect refused". */
        state |= APPLE_BCM_WIFI_PROTO_NEG_JOIN_UNSUPPORTED;
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "firmware reports join interface version %lu; this driver "
               "implements v0/v1 only, so every join will be refused by name "
               "until a v%lu builder exists\n",
               hw->JoinVersion, hw->JoinVersion);
    }

    /*
     * "scan_ver": struct brcmf_scan_version_le { __le16 version; __le16
     * length; __le16 scan_ver_major; } (fwil_types.h:1077-1081); absent
     * means version 1 (feature.c:393-400).
     */
    responseLength = 0;
    RtlZeroMemory(reply, sizeof(reply));
    status = AppleBcmWifiHwIovarGet(Context, "scan_ver", reply, 6u,
                                    &responseLength);
    if (NT_SUCCESS(status) && responseLength >= 6u) {
        hw->ScanVersion = AppleBcmWifiReadLe16(reply + 4);
        state |= APPLE_BCM_WIFI_PROTO_NEG_SCAN_VER_OK;
    }
    if (hw->ScanVersion > 3u) {
        /* ScanCore implements v1/v2/v3 (v3 == v2 layout). v4 adds a
         * scan_type_ext field (scan_param.c:421-444) and is refused by name
         * rather than sent in a guessed layout. */
        state |= APPLE_BCM_WIFI_PROTO_NEG_SCAN_UNSUPPORTED;
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "firmware reports scan interface version %lu; ScanCore "
               "implements v1/v2/v3 only, so every scan will be refused by name "
               "until a v%lu builder exists\n",
               hw->ScanVersion, hw->ScanVersion);
    }

    /*
     * "event_msgs_ext" support probe: an int GET of the iovar, success =
     * supported -- brcmf_feat_iovar_int_get() applied to this name is
     * exactly the reference's probe (feature.c:353).
     */
    responseLength = 0;
    RtlZeroMemory(reply, sizeof(reply));
    status = AppleBcmWifiHwIovarGet(Context, "event_msgs_ext", reply, 4u,
                                    &responseLength);
    if (NT_SUCCESS(status)) {
        hw->EventMsgsExtSupported = TRUE;
        state |= APPLE_BCM_WIFI_PROTO_NEG_EVENT_MSGS_EXT;
    }

    hw->VersionsNegotiated = TRUE;
    Context->StartTelemetry.proto_negotiate_state = state;
    Context->StartTelemetry.proto_join_version = hw->JoinVersion;
    Context->StartTelemetry.proto_scan_version = hw->ScanVersion;
    Context->StartTelemetry.proto_wlc_version =
        ((uint32_t)hw->WlcVersionMajor << 16) | hw->WlcVersionMinor;

    HW_LOG(DPFLTR_INFO_LEVEL,
           "firmware interface versions negotiated: join v%lu (%s), scan "
           "v%lu (%s), wlc %u.%u, event_msgs_ext %s (state 0x%04lx)\n",
           hw->JoinVersion,
           (state & APPLE_BCM_WIFI_PROTO_NEG_JOIN_VER_OK) ? "join_ver iovar"
           : (state & APPLE_BCM_WIFI_PROTO_NEG_JOIN_FROM_WLC)
               ? "wlc_ver rule"
               : "default",
           hw->ScanVersion,
           (state & APPLE_BCM_WIFI_PROTO_NEG_SCAN_VER_OK) ? "scan_ver iovar"
                                                          : "default",
           hw->WlcVersionMajor, hw->WlcVersionMinor,
           hw->EventMsgsExtSupported ? "supported" : "absent", state);
}

/* BRCMF_DCMD_MEDLEN (brcmfmac core.h): the buffer size the reference hands
 * to the "chanspecs" GET (cfg80211.c:6979-6986). */
#define APPLE_BCM_WIFI_DCMD_MEDLEN 1536u

NTSTATUS
AppleBcmWifiHwQueryRadioCapabilities(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                     struct apple_bcm_wifi_radio_caps *Caps)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    static const char kChanspecs[] = "chanspecs";
    UCHAR reply[8];
    uint16_t responseLength;
    UCHAR *buffer;
    NTSTATUS status;

    if (Caps == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Caps, sizeof(*Caps));
    Caps->ChanspecsStatus = STATUS_DEVICE_NOT_READY;

    if (!hw->HostReady || !hw->FirmwareRunning)
        return STATUS_INVALID_DEVICE_STATE;
    if (hw->IoType == 0) {
        /* No io type = no chanspec encoding = nothing may be decoded. The
         * refusal lives in AppleBcmWifiParseChanspecList() too; refusing
         * here as well names the reason at the call site. */
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "radio-capability query refused: the D11 io type was never "
               "read, so chanspecs cannot be decoded under a known "
               "encoding\n");
        return STATUS_INVALID_DEVICE_STATE;
    }

    /*
     * "chanspecs": the regulatory-filtered channel list for the current
     * locale, exactly the GET brcmf_construct_chaninfo() issues
     * (cfg80211.c:6979-6990) with the same BRCMF_DCMD_MEDLEN buffer. The
     * reply is struct brcmf_chanspec_list: __le32 count + __le32 elements.
     */
    buffer = (UCHAR *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(kChanspecs) + APPLE_BCM_WIFI_DCMD_MEDLEN,
        APPLE_BCM_WIFI_POOL_TAG);
    if (buffer == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(buffer, sizeof(kChanspecs) + APPLE_BCM_WIFI_DCMD_MEDLEN);
    RtlCopyMemory(buffer, kChanspecs, sizeof(kChanspecs));
    responseLength = 0;
    status = AppleBcmWifiHwIoctl(
        Context, APPLE_BCM_WIFI_C_GET_VAR, buffer,
        (uint16_t)(sizeof(kChanspecs) + APPLE_BCM_WIFI_DCMD_MEDLEN), buffer,
        (uint16_t)APPLE_BCM_WIFI_DCMD_MEDLEN, &responseLength);
    Caps->ChanspecsStatus = status;
    if (NT_SUCCESS(status) && responseLength >= 4u) {
        Caps->ChanspecTotal = (uint32_t)buffer[0] | ((uint32_t)buffer[1] << 8) |
                              ((uint32_t)buffer[2] << 16) |
                              ((uint32_t)buffer[3] << 24);
        Caps->ChanspecCount = (uint32_t)AppleBcmWifiParseChanspecList(
            buffer,
            responseLength < APPLE_BCM_WIFI_DCMD_MEDLEN
                ? responseLength
                : APPLE_BCM_WIFI_DCMD_MEDLEN,
            hw->IoType, Caps->Chanspecs, APPLE_BCM_WIFI_MAX_CHANSPECS);
        if (Caps->ChanspecCount != 0)
            Caps->ProbeState |= APPLE_BCM_WIFI_PHY_PROBE_CHANSPECS_OK;
    }
    ExFreePoolWithTag(buffer, APPLE_BCM_WIFI_POOL_TAG);
    if (!NT_SUCCESS(status)) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "the chanspecs iovar failed (0x%08lx); no measured channel "
               "list exists, so no band capabilities may be published\n",
               status);
    }

    /* "nmode" / "vhtmode": which PHY generations the firmware itself claims
     * (cfg80211.c:7500,7514). A failed GET leaves the OK bit clear -- the
     * capability is then simply not published. */
    responseLength = 0;
    RtlZeroMemory(reply, sizeof(reply));
    if (NT_SUCCESS(AppleBcmWifiHwIovarGet(Context, "nmode", reply, 4u,
                                          &responseLength)) &&
        responseLength >= 4u) {
        Caps->Nmode = (uint32_t)reply[0] | ((uint32_t)reply[1] << 8) |
                      ((uint32_t)reply[2] << 16) | ((uint32_t)reply[3] << 24);
        Caps->ProbeState |= APPLE_BCM_WIFI_PHY_PROBE_NMODE_OK;
        if (Caps->Nmode != 0)
            Caps->ProbeState |= APPLE_BCM_WIFI_PHY_PROBE_NMODE_ON;
    }
    responseLength = 0;
    RtlZeroMemory(reply, sizeof(reply));
    if (NT_SUCCESS(AppleBcmWifiHwIovarGet(Context, "vhtmode", reply, 4u,
                                          &responseLength)) &&
        responseLength >= 4u) {
        Caps->Vhtmode = (uint32_t)reply[0] | ((uint32_t)reply[1] << 8) |
                        ((uint32_t)reply[2] << 16) | ((uint32_t)reply[3] << 24);
        Caps->ProbeState |= APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_OK;
        if (Caps->Vhtmode != 0)
            Caps->ProbeState |= APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_ON;
    }

    /*
     * "he" ENABLE, which is an xtlv iovar: the request is the name followed
     * by an xtlv header { __le16 id = BRCMF_HE_CMD_ENABLE (0); __le16 len =
     * 1; } and the 32-bit-aligned value byte (brcmf_fil_xtlv_int8_get ->
     * brcmf_create_xtlv, fwil.c:354-372,404-431; cfg80211.c:7504-7505). The
     * reply's first byte is the value.
     */
    {
        static const char kHe[] = "he";
        UCHAR heRequest[sizeof(kHe) + 8];
        UCHAR heReply[4];

        RtlZeroMemory(heRequest, sizeof(heRequest));
        RtlCopyMemory(heRequest, kHe, sizeof(kHe));
        /* id = 0 (ENABLE), len = 1, value byte + pad already zero. */
        heRequest[sizeof(kHe) + 2] = 1u;
        responseLength = 0;
        RtlZeroMemory(heReply, sizeof(heReply));
        status = AppleBcmWifiHwIoctl(
            Context, APPLE_BCM_WIFI_C_GET_VAR, heRequest,
            (uint16_t)(sizeof(kHe) + 8u), heReply, (uint16_t)sizeof(heReply),
            &responseLength);
        if (NT_SUCCESS(status) && responseLength >= 1u) {
            Caps->HeEnabled = heReply[0];
            Caps->ProbeState |= APPLE_BCM_WIFI_PHY_PROBE_HE_OK;
            if (Caps->HeEnabled != 0)
                Caps->ProbeState |= APPLE_BCM_WIFI_PHY_PROBE_HE_ON;
        }
    }

    /* "rxchain"/"txchain": stream counts are the popcount of the chain
     * masks (cfg80211.c:7526-7550). A failed GET leaves 0 = unmeasured;
     * the reference substitutes 1, but a substituted number is exactly what
     * this driver does not publish. */
    responseLength = 0;
    RtlZeroMemory(reply, sizeof(reply));
    if (NT_SUCCESS(AppleBcmWifiHwIovarGet(Context, "rxchain", reply, 4u,
                                          &responseLength)) &&
        responseLength >= 4u) {
        uint32_t chain = (uint32_t)reply[0] | ((uint32_t)reply[1] << 8) |
                         ((uint32_t)reply[2] << 16) |
                         ((uint32_t)reply[3] << 24);

        Caps->ProbeState |= APPLE_BCM_WIFI_PHY_PROBE_RXCHAIN_OK;
        while (chain != 0) {
            Caps->RxStreams++;
            chain &= chain - 1u;
        }
    }
    responseLength = 0;
    RtlZeroMemory(reply, sizeof(reply));
    if (NT_SUCCESS(AppleBcmWifiHwIovarGet(Context, "txchain", reply, 4u,
                                          &responseLength)) &&
        responseLength >= 4u) {
        uint32_t chain = (uint32_t)reply[0] | ((uint32_t)reply[1] << 8) |
                         ((uint32_t)reply[2] << 16) |
                         ((uint32_t)reply[3] << 24);

        Caps->ProbeState |= APPLE_BCM_WIFI_PHY_PROBE_TXCHAIN_OK;
        while (chain != 0) {
            Caps->TxStreams++;
            chain &= chain - 1u;
        }
    }

    Context->StartTelemetry.chanspecs_status = (int32_t)Caps->ChanspecsStatus;
    Context->StartTelemetry.chanspec_total = Caps->ChanspecTotal;
    Context->StartTelemetry.phy_probe_state = Caps->ProbeState;

    HW_LOG(DPFLTR_INFO_LEVEL,
           "radio capabilities measured: %lu/%lu chanspecs decoded, nmode=%lu "
           "vhtmode=%lu he=%u rx-streams=%lu tx-streams=%lu (probe state "
           "0x%04lx)\n",
           Caps->ChanspecCount, Caps->ChanspecTotal, Caps->Nmode,
           Caps->Vhtmode, Caps->HeEnabled, Caps->RxStreams, Caps->TxStreams,
           Caps->ProbeState);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleBcmWifiHwRunIovarOps(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                          const struct apple_bcm_wifi_iovar_op *Ops,
                          size_t OpCount)
{
    size_t index;

    for (index = 0; index < OpCount; index++) {
        NTSTATUS status = AppleBcmWifiHwIoctl(
            Context, Ops[index].command, Ops[index].payload,
            Ops[index].payload_length, NULL, 0, NULL);

        if (!NT_SUCCESS(status)) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "iovar op %Iu of %Iu (command %u, %u byte payload) failed "
                   "0x%08lx; aborting the sequence rather than leaving the "
                   "firmware half-configured\n",
                   index + 1, OpCount, Ops[index].command,
                   Ops[index].payload_length, status);
            return status;
        }
    }
    return STATUS_SUCCESS;
}

/* ==========================================================================
 * TX
 * ========================================================================== */

static NTSTATUS
AppleBcmWifiHwCreateTxFlowRingHeld(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                   const UCHAR SourceAddress[6],
                                   const UCHAR DestinationAddress[6]);

/* Submit-and-wait like an IOCTL, so held under HwRundown like one. */
NTSTATUS
AppleBcmWifiHwCreateTxFlowRing(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                               const UCHAR SourceAddress[6],
                               const UCHAR DestinationAddress[6])
{
    NTSTATUS status;

    if (InterlockedCompareExchange(&Context->RuntimeRecoveryInProgress, 0, 0) !=
            0 &&
        PsGetCurrentThread() != Context->RuntimeRecoveryThread)
        return STATUS_DEVICE_NOT_READY;
    if (!AppleBcmWifiHwAccessBegin(Context))
        return STATUS_POWER_STATE_INVALID;
    status = AppleBcmWifiHwCreateTxFlowRingHeld(Context, SourceAddress,
                                                DestinationAddress);
    AppleBcmWifiHwAccessEnd(Context);
    return status;
}

static NTSTATUS
AppleBcmWifiHwCreateTxFlowRingHeld(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                   const UCHAR SourceAddress[6],
                                   const UCHAR DestinationAddress[6])
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    APPLE_BCM_WIFI_FLOWRING_CREATE_REQUEST create;
    PVOID virtualAddress = NULL;
    uint64_t iova = 0;
    /* BRCMF_H2D_TXFLOWRING_MAX_ITEM 512, ITEMSIZE 48 (msgbuf.h:15,24). */
    const uint16_t maxItems = 512;
    const uint16_t itemSize = 48;
    SIZE_T bytes = (SIZE_T)maxItems * itemSize;
    ULONG waited;

    if (!hw->HostReady)
        return STATUS_INVALID_DEVICE_STATE;
    if (hw->TxFlowRing.Live)
        return STATUS_SUCCESS;

    if (!AppleBcmDartArenaAlloc(&Context->Arena, bytes,
                                NTASI_DART_CLIENT_PAGE_SIZE, &virtualAddress,
                                &iova)) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "arena exhausted allocating the TX flow ring\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(virtualAddress, bytes);

    /*
     * Flow-ring ids continue the H2D SUBMISSION ring numbering, not the
     * combined common-ring numbering -- see the note on
     * APPLE_BCM_WIFI_FLOWRING_ID_START. The id and the H2D write-index slot
     * are therefore the same number, which is why they are derived from one
     * constant below rather than computed independently.
     */
    if (hw->RingInfo.MaxFlowRings == 0) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "firmware reports zero flow rings; TX is impossible\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    hw->TxFlowRingId = APPLE_BCM_WIFI_FLOWRING_ID_START;

    hw->TxFlowRing.Virtual = (PUCHAR)virtualAddress;
    hw->TxFlowRing.Iova = iova;
    hw->TxFlowRing.Id = hw->TxFlowRingId;
    hw->TxFlowRing.HostToDevice = TRUE;
    AppleBcmWifiRingStateInit(&hw->TxFlowRing.State, maxItems, itemSize);
    /*
     * A flow ring's index slots continue the H2D submission-ring array, so its
     * class index is the number of common H2D rings plus its position among
     * the flow rings (here: the first) -- in BOTH index modes; the reference's
     * flow-ring loop advances the same h2d_w/r cursors at the same idx_offset
     * stride the common rings used (pcie.c:1516-1530). In DMA mode the slot
     * must actually exist in the H2D arrays, whose length is
     * max_submissionrings.
     */
    if (hw->DmaIndexMode) {
        if ((ULONG)APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT >=
            hw->RingInfo.MaxSubmissionRings) {
            HW_LOG(DPFLTR_ERROR_LEVEL,
                   "max_submissionrings %u leaves no DMA index slot for a "
                   "flow ring\n",
                   hw->RingInfo.MaxSubmissionRings);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        hw->TxFlowRing.WriteIndexSlot =
            hw->DmaIndexLayout.h2d_write_offset +
            APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT * (ULONG)hw->DmaIndexSize;
        hw->TxFlowRing.ReadIndexSlot =
            hw->DmaIndexLayout.h2d_read_offset +
            APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT * (ULONG)hw->DmaIndexSize;
    } else {
        hw->TxFlowRing.WriteIndexSlot =
            hw->RingInfo.H2DWriteIndexAddress +
            APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT * (ULONG)sizeof(uint32_t);
        hw->TxFlowRing.ReadIndexSlot =
            hw->RingInfo.H2DReadIndexAddress +
            APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT * (ULONG)sizeof(uint32_t);
    }
    (VOID)AppleBcmWifiRingIndexWrite16(Context, hw->TxFlowRing.WriteIndexSlot,
                                       0);
    (VOID)AppleBcmWifiRingIndexWrite16(Context, hw->TxFlowRing.ReadIndexSlot,
                                       0);

    RtlZeroMemory(&create, sizeof(create));
    create.Header.Type = APPLE_BCM_WIFI_MSG_FLOW_RING_CREATE;
    create.Header.InterfaceIndex = 0;
    create.Header.RequestId = hw->TxFlowRingId;
    RtlCopyMemory(create.DestinationAddress, DestinationAddress, 6);
    RtlCopyMemory(create.SourceAddress, SourceAddress, 6);
    create.TrafficIdentifier = 0;
    create.FlowRingId = hw->TxFlowRingId;
    create.MaxItems = maxItems;
    create.ItemLength = itemSize;
    create.FlowRingAddress.Low = (uint32_t)(iova & 0xffffffffu);
    create.FlowRingAddress.High = (uint32_t)(iova >> 32);

    hw->TxFlowRingLive = FALSE;
    if (!AppleBcmWifiRingSubmit(
            Context,
            &hw->CommonRings[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT], &create,
            sizeof(create))) {
        HW_LOG(DPFLTR_ERROR_LEVEL, "%s",
               "control submit ring full; cannot create the TX flow ring\n");
        return STATUS_DEVICE_BUSY;
    }

    /* Bounded wait for the create completion, same discipline as the IOCTL
     * channel: polled when no interrupt has ever been seen, and loud on
     * timeout. */
    {
        ULONG64 start100ns = KeQueryInterruptTime();

        for (waited = 0; waited < APPLE_BCM_WIFI_IOCTL_TIMEOUT_MS;
             waited = AppleBcmWifiElapsedMs(start100ns)) {
            if (hw->TxFlowRingLive)
                break;
            if (AppleBcmWifiHwClosing(Context))
                break;
            AppleBcmWifiStallMs(APPLE_BCM_WIFI_RING_POLL_INTERVAL_MS);
            if (!hw->InterruptSeen || waited >= 50u)
                AppleBcmWifiHwServiceRingsHeld(Context);
        }
    }
    if (!hw->TxFlowRingLive) {
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "TX flow ring %u was not confirmed within %lu ms; TX stays "
               "disabled\n",
               hw->TxFlowRingId, APPLE_BCM_WIFI_IOCTL_TIMEOUT_MS);
        return STATUS_IO_TIMEOUT;
    }

    hw->TxFlowRing.Live = TRUE;
    HW_LOG(DPFLTR_INFO_LEVEL,
           "TX flow ring %u live: %u x %u at iova 0x%llx\n", hw->TxFlowRingId,
           maxItems, itemSize, (unsigned long long)iova);
    return STATUS_SUCCESS;
}

VOID
AppleBcmWifiHwDetachUnicastFlowRing(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    if (Context == NULL || !Context->Hardware.TxUnicastFlowRing.Live)
        return;

    AppleBcmWifiSetRingLive(Context, &Context->Hardware.TxUnicastFlowRing,
                            FALSE);
}

VOID
AppleBcmWifiHwTeardownUnicastFlowRing(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw;
    APPLE_BCM_WIFI_FLOWRING_DELETE_REQUEST delReq;
    ULONG waited;

    if (Context == NULL ||
        (InterlockedCompareExchange(&Context->RuntimeRecoveryInProgress, 0,
                                    0) != 0 &&
         PsGetCurrentThread() != Context->RuntimeRecoveryThread))
        return;
    hw = &Context->Hardware;

    AppleBcmWifiHwDetachUnicastFlowRing(Context);
    if (!hw->TxUnicastFlowRingCreated) {
        RtlZeroMemory(hw->TxUnicastBssid, sizeof(hw->TxUnicastBssid));
        RtlZeroMemory(hw->TxUnicastSourceMac, sizeof(hw->TxUnicastSourceMac));
        return;
    }
    if (KeGetCurrentIrql() > PASSIVE_LEVEL || !hw->HostReady ||
        !hw->FirmwareRunning)
        return;
    if (!AppleBcmWifiHwAccessBegin(Context))
        return;

    RtlZeroMemory(&delReq, sizeof(delReq));
    delReq.Header.Type = APPLE_BCM_WIFI_MSG_FLOW_RING_DELETE;
    delReq.Header.InterfaceIndex = 0;
    delReq.Header.RequestId = hw->TxUnicastFlowRingId;
    delReq.FlowRingId = hw->TxUnicastFlowRingId;
    delReq.Reason = 0;

    hw->TxUnicastFlowRingDeleted = FALSE;
    hw->TxUnicastFlowRingLive = FALSE;
    if (AppleBcmWifiRingSubmit(
            Context, &hw->CommonRings[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT],
            &delReq, sizeof(delReq))) {
        ULONG64 start100ns = KeQueryInterruptTime();

        for (waited = 0; waited < 500u;
             waited = AppleBcmWifiElapsedMs(start100ns)) {
            if (hw->TxUnicastFlowRingDeleted || AppleBcmWifiHwClosing(Context))
                break;
            AppleBcmWifiStallMs(APPLE_BCM_WIFI_RING_POLL_INTERVAL_MS);
            if (!hw->InterruptSeen || waited >= 20u)
                AppleBcmWifiHwServiceRingsHeld(Context);
        }
        if (hw->TxUnicastFlowRingDeleted) {
            HW_LOG(DPFLTR_INFO_LEVEL, "unicast TX flow ring %u deleted\n",
                   hw->TxUnicastFlowRingId);
        } else {
            HW_LOG(DPFLTR_WARNING_LEVEL,
                   "unicast TX flow ring %u delete not confirmed within 500 ms\n",
                   hw->TxUnicastFlowRingId);
        }
    }

    hw->TxUnicastFlowRingCreated = FALSE;
    RtlZeroMemory(hw->TxUnicastBssid, sizeof(hw->TxUnicastBssid));
    RtlZeroMemory(hw->TxUnicastSourceMac, sizeof(hw->TxUnicastSourceMac));
    AppleBcmWifiHwAccessEnd(Context);
}

VOID
AppleBcmWifiHwConfigureConnectedLink(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                     const UCHAR Bssid[6])
{
    PAPPLE_BCM_WIFI_HARDWARE hw;
    uint32_t pmOff = 0u;
    BOOLEAN bssidValid = FALSE;
    ULONG i;

    if (Context == NULL ||
        (InterlockedCompareExchange(&Context->RuntimeRecoveryInProgress, 0,
                                    0) != 0 &&
         PsGetCurrentThread() != Context->RuntimeRecoveryThread))
        return;
    hw = &Context->Hardware;
    if (KeGetCurrentIrql() > PASSIVE_LEVEL || !hw->HostReady ||
        !hw->FirmwareRunning)
        return;

    /* Re-apply PM_OFF post-association so firmware never enters 802.11 PS
     * beacon-sleep during TCP transfers. */
    (VOID)AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_SET_PM, &pmOff,
                              sizeof(pmOff), NULL, 0, NULL);

    if (Bssid == NULL)
        return;
    for (i = 0; i < 6; ++i) {
        if (Bssid[i] != 0u) {
            bssidValid = TRUE;
            break;
        }
    }
    if (bssidValid) {
        /* Authorize the AP peer SCB (BRCMF_C_SET_SCB_AUTHORIZE = 121),
         * mirroring brcmf_cfg80211_change_station(NL80211_STA_FLAG_AUTHORIZED)
         * after the host 4-way handshake installs pairwise keys. Without
         * AUTH_8021X on the peer SCB, firmware withholds TX/RX A-MPDU Block-ACK
         * aggregation. */
        NTSTATUS authSt = AppleBcmWifiHwIoctl(
            Context, APPLE_BCM_WIFI_C_SET_SCB_AUTHORIZE, Bssid, 6u, NULL, 0,
            NULL);
        if (!NT_SUCCESS(authSt)) {
            HW_LOG(DPFLTR_WARNING_LEVEL,
                   "BRCMF_C_SET_SCB_AUTHORIZE failed: 0x%08lx\n",
                   (ULONG)authSt);
        }
    }
    if (!bssidValid || hw->RingInfo.MaxFlowRings < 2)
        return;
    if (hw->TxUnicastFlowRing.Live && hw->TxUnicastFlowRingCreated &&
        RtlEqualMemory(hw->TxUnicastBssid, Bssid, 6) &&
        RtlEqualMemory(hw->TxUnicastSourceMac, Context->MacAddress, 6))
        return;

    /* If a unicast flow ring was previously created for another AP BSSID,
     * another station MAC, or a detached association, delete it cleanly on
     * firmware before re-initializing the ring slot (reusing its arena buffer). */
    if (hw->TxUnicastFlowRingCreated || hw->TxUnicastFlowRing.Live)
        AppleBcmWifiHwTeardownUnicastFlowRing(Context);

    if (!AppleBcmWifiHwAccessBegin(Context))
        return;

    /* Create a dedicated unicast TX flow ring targeting the AP BSSID so
     * firmware uses full 802.11n/ac/ax A-MPDU MCS rates instead of basic
     * broadcast/multicast rates for TCP ACKs and uploads. */
    {
        APPLE_BCM_WIFI_FLOWRING_CREATE_REQUEST create;
        const uint16_t maxItems = 512;
        const uint16_t itemSize = 48;
        SIZE_T bytes = (SIZE_T)maxItems * itemSize;
        PVOID virtualAddress = hw->TxUnicastFlowRing.Virtual;
        uint64_t iova = hw->TxUnicastFlowRing.Iova;
        ULONG slotIndex = APPLE_BCM_WIFI_H2D_COMMON_RING_COUNT + 1u;
        ULONG waited;

        if (hw->DmaIndexMode &&
            slotIndex >= hw->RingInfo.MaxSubmissionRings) {
            AppleBcmWifiHwAccessEnd(Context);
            return;
        }

        if (virtualAddress == NULL) {
            if (!AppleBcmDartArenaAlloc(&Context->Arena, bytes,
                                        NTASI_DART_CLIENT_PAGE_SIZE,
                                        &virtualAddress, &iova)) {
                AppleBcmWifiHwAccessEnd(Context);
                return;
            }
        }
        RtlZeroMemory(virtualAddress, bytes);

        hw->TxUnicastFlowRingId =
            (uint16_t)(APPLE_BCM_WIFI_FLOWRING_ID_START + 1u);
        hw->TxUnicastFlowRing.Virtual = (PUCHAR)virtualAddress;
        hw->TxUnicastFlowRing.Iova = iova;
        hw->TxUnicastFlowRing.Id = hw->TxUnicastFlowRingId;
        hw->TxUnicastFlowRing.HostToDevice = TRUE;
        AppleBcmWifiRingStateInit(&hw->TxUnicastFlowRing.State, maxItems,
                                  itemSize);

        if (hw->DmaIndexMode) {
            hw->TxUnicastFlowRing.WriteIndexSlot =
                hw->DmaIndexLayout.h2d_write_offset +
                slotIndex * (ULONG)hw->DmaIndexSize;
            hw->TxUnicastFlowRing.ReadIndexSlot =
                hw->DmaIndexLayout.h2d_read_offset +
                slotIndex * (ULONG)hw->DmaIndexSize;
        } else {
            hw->TxUnicastFlowRing.WriteIndexSlot =
                hw->RingInfo.H2DWriteIndexAddress +
                slotIndex * (ULONG)sizeof(uint32_t);
            hw->TxUnicastFlowRing.ReadIndexSlot =
                hw->RingInfo.H2DReadIndexAddress +
                slotIndex * (ULONG)sizeof(uint32_t);
        }
        (VOID)AppleBcmWifiRingIndexWrite16(
            Context, hw->TxUnicastFlowRing.WriteIndexSlot, 0);
        (VOID)AppleBcmWifiRingIndexWrite16(
            Context, hw->TxUnicastFlowRing.ReadIndexSlot, 0);

        RtlZeroMemory(&create, sizeof(create));
        create.Header.Type = APPLE_BCM_WIFI_MSG_FLOW_RING_CREATE;
        create.Header.InterfaceIndex = 0;
        create.Header.RequestId = hw->TxUnicastFlowRingId;
        RtlCopyMemory(create.DestinationAddress, Bssid, 6);
        RtlCopyMemory(create.SourceAddress, Context->MacAddress, 6);
        create.TrafficIdentifier = 0;
        create.FlowRingId = hw->TxUnicastFlowRingId;
        create.MaxItems = maxItems;
        create.ItemLength = itemSize;
        create.FlowRingAddress.Low = (uint32_t)(iova & 0xffffffffu);
        create.FlowRingAddress.High = (uint32_t)(iova >> 32);

        hw->TxUnicastFlowRingLive = FALSE;
        if (!AppleBcmWifiRingSubmit(
                Context,
                &hw->CommonRings[APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT],
                &create, sizeof(create))) {
            AppleBcmWifiHwAccessEnd(Context);
            return;
        }

        {
            ULONG64 start100ns = KeQueryInterruptTime();

            for (waited = 0; waited < 500u;
                 waited = AppleBcmWifiElapsedMs(start100ns)) {
                if (hw->TxUnicastFlowRingLive || AppleBcmWifiHwClosing(Context))
                    break;
                AppleBcmWifiStallMs(APPLE_BCM_WIFI_RING_POLL_INTERVAL_MS);
                if (!hw->InterruptSeen || waited >= 20u)
                    AppleBcmWifiHwServiceRingsHeld(Context);
            }
        }
        if (hw->TxUnicastFlowRingLive) {
            RtlCopyMemory(hw->TxUnicastBssid, Bssid, 6);
            RtlCopyMemory(hw->TxUnicastSourceMac, Context->MacAddress, 6);
            hw->TxUnicastFlowRingCreated = TRUE;
            AppleBcmWifiSetRingLive(Context, &hw->TxUnicastFlowRing, TRUE);
            HW_LOG(DPFLTR_INFO_LEVEL,
                   "unicast TX flow ring %u live for AP %02x:%02x:%02x:%02x:%02x:%02x\n",
                   hw->TxUnicastFlowRingId, Bssid[0], Bssid[1], Bssid[2],
                   Bssid[3], Bssid[4], Bssid[5]);
        } else {
            HW_LOG(DPFLTR_WARNING_LEVEL,
                   "unicast TX flow ring %u not confirmed within 500 ms; "
                   "keeping fallback TX flow ring %u\n",
                   hw->TxUnicastFlowRingId, hw->TxFlowRingId);
        }
    }
    AppleBcmWifiHwAccessEnd(Context);
}

NTSTATUS
AppleBcmWifiHwSetIovarU32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                          const char *Name, uint32_t Value)
{
    UCHAR req[64];
    size_t nlen;

    if (Context == NULL || Name == NULL)
        return STATUS_INVALID_PARAMETER;
    nlen = strlen(Name) + 1u;
    if (nlen + 4u > sizeof(req))
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(req, sizeof(req));
    RtlCopyMemory(req, Name, nlen);
    req[nlen + 0u] = (UCHAR)(Value & 0xffu);
    req[nlen + 1u] = (UCHAR)((Value >> 8) & 0xffu);
    req[nlen + 2u] = (UCHAR)((Value >> 16) & 0xffu);
    req[nlen + 3u] = (UCHAR)((Value >> 24) & 0xffu);
    return AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_SET_VAR, req,
                               (uint16_t)(nlen + 4u), NULL, 0, NULL);
}

static VOID
AppleBcmWifiHwSetCmdU32(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, uint32_t Cmd,
                        uint32_t Val)
{
    UCHAR buf[4];

    buf[0] = (UCHAR)(Val & 0xffu);
    buf[1] = (UCHAR)((Val >> 8) & 0xffu);
    buf[2] = (UCHAR)((Val >> 16) & 0xffu);
    buf[3] = (UCHAR)((Val >> 24) & 0xffu);
    (VOID)AppleBcmWifiHwIoctl(Context, Cmd, buf, (uint16_t)sizeof(buf), NULL, 0,
                              NULL);
}

static VOID
AppleBcmWifiHwSetIovarU32Pair(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                              const char *Name, uint32_t Val0, uint32_t Val1)
{
    UCHAR buf[36];
    size_t nlen = strlen(Name) + 1u;

    if (nlen + 8u > sizeof(buf))
        return;
    RtlZeroMemory(buf, sizeof(buf));
    RtlCopyMemory(buf, Name, nlen);
    buf[nlen + 0] = (UCHAR)(Val0 & 0xffu);
    buf[nlen + 1] = (UCHAR)((Val0 >> 8) & 0xffu);
    buf[nlen + 2] = (UCHAR)((Val0 >> 16) & 0xffu);
    buf[nlen + 3] = (UCHAR)((Val0 >> 24) & 0xffu);
    buf[nlen + 4] = (UCHAR)(Val1 & 0xffu);
    buf[nlen + 5] = (UCHAR)((Val1 >> 8) & 0xffu);
    buf[nlen + 6] = (UCHAR)((Val1 >> 16) & 0xffu);
    buf[nlen + 7] = (UCHAR)((Val1 >> 24) & 0xffu);
    (VOID)AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_SET_VAR, buf,
                              (uint16_t)(nlen + 8u), NULL, 0, NULL);
}

static VOID
AppleBcmWifiHwSetHeEnable(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context, uint8_t Enable)
{
    static const char kHe[] = "he";
    UCHAR req[sizeof(kHe) + 8u];

    RtlZeroMemory(req, sizeof(req));
    RtlCopyMemory(req, kHe, sizeof(kHe));
    /* xtlv { __le16 id = BRCMF_HE_CMD_ENABLE (0); __le16 len = 1; u8 val } */
    req[sizeof(kHe) + 2u] = 1u;
    req[sizeof(kHe) + 4u] = Enable;
    (VOID)AppleBcmWifiHwIoctl(Context, APPLE_BCM_WIFI_C_SET_VAR, req,
                              (uint16_t)sizeof(req), NULL, 0, NULL);
}

VOID
AppleBcmWifiHwConfigureDonglePreUp(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ULONG linkStatusControl = 0;

    /* Disable PCIe ASPM L0s/L1 on BCM4387 to eliminate link exit latency
     * jitter on high-rate msgbuf DMA & doorbells. */
    if (NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_CFGREG_LINK_STATUS_CTRL,
            &linkStatusControl)) &&
        (linkStatusControl & APPLE_BCM_WIFI_LINK_CTRL_ASPM_MASK) != 0u) {
        (VOID)AppleBcmWifiConfigWrite32(
            Context, APPLE_BCM_WIFI_CFGREG_LINK_STATUS_CTRL,
            linkStatusControl & ~APPLE_BCM_WIFI_LINK_CTRL_ASPM_MASK);
    }

    /* Program radio-down capabilities BEFORE BRCMF_C_UP so firmware does not
     * reject bw_cap / wme / HE enable with BCME_NOTDOWN. */
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "mpc", 0u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "wme", 1u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "nmode", 1u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "vhtmode", 1u);
    AppleBcmWifiHwSetHeEnable(Context, 1u);
    AppleBcmWifiHwSetIovarU32Pair(Context, "bw_cap", 1u, 0x7u); /* 5 GHz: 20/40/80 */
    AppleBcmWifiHwSetIovarU32Pair(Context, "bw_cap", 2u, 0x3u); /* 2.4 GHz: 20/40 */
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "amsdu", 1u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "txbf", 1u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "ampdu_ba_wsize", 64u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "bcn_timeout", 20u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "roam_off", 1u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "arpoe", 0u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "ndoe", 0u);
}

VOID
AppleBcmWifiHwConfigureDongle(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    /* Post-UP runtime scan dwell bounds, frameburst, and PM_OFF so 5 GHz
     * TCP and VPN streams never throttle behind 802.11 PS-Poll cycles. */
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "mpc", 0u);
    AppleBcmWifiHwSetCmdU32(Context, APPLE_BCM_WIFI_C_SET_PM, 0u);
    AppleBcmWifiHwSetCmdU32(Context, 185u, 20u); /* WLC_SET_SCAN_CHANNEL_TIME */
    AppleBcmWifiHwSetCmdU32(Context, 187u, 20u); /* WLC_SET_SCAN_UNASSOC_TIME */
    AppleBcmWifiHwSetCmdU32(Context, 258u, 40u); /* WLC_SET_SCAN_PASSIVE_TIME */
    AppleBcmWifiHwSetCmdU32(Context, 189u, 60u); /* WLC_SET_SCAN_HOME_TIME */
    AppleBcmWifiHwSetCmdU32(Context, APPLE_BCM_WIFI_C_SET_FAKEFRAG, 1u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "ampdu_ba_wsize", 64u);
    (VOID)AppleBcmWifiHwSetIovarU32(Context, "allmulti", 1u);
}

VOID
AppleBcmWifiHwSetConnectedProfile(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                  BOOLEAN Connected)
{
    if (Context == NULL ||
        (InterlockedCompareExchange(&Context->RuntimeRecoveryInProgress, 0,
                                    0) != 0 &&
         PsGetCurrentThread() != Context->RuntimeRecoveryThread) ||
        !Context->Hardware.HostReady || !Context->Hardware.FirmwareRunning)
        return;
    if (Connected) {
        (VOID)AppleBcmWifiHwSetIovarU32(Context, "mpc", 0u);
        AppleBcmWifiHwSetCmdU32(Context, APPLE_BCM_WIFI_C_SET_PM, 0u);
        (VOID)AppleBcmWifiHwSetIovarU32(Context, "wme", 1u);
        AppleBcmWifiHwSetCmdU32(Context, APPLE_BCM_WIFI_C_SET_FAKEFRAG, 1u);
        (VOID)AppleBcmWifiHwSetIovarU32(Context, "ampdu_ba_wsize", 64u);
        (VOID)AppleBcmWifiHwSetIovarU32(Context, "amsdu", 1u);
        (VOID)AppleBcmWifiHwSetIovarU32(Context, "txbf", 1u);
    } else {
        AppleBcmWifiHwSetCmdU32(Context, APPLE_BCM_WIFI_C_SET_PM, 2u);
        (VOID)AppleBcmWifiHwSetIovarU32(Context, "mpc", 1u);
    }
}

static BOOLEAN
AppleBcmWifiHwSubmitPreparedTransmitHeld(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                         ULONG FrameLength,
                                         BOOLEAN RingDoorbell);

/* The TX post reaches the flow ring and its doorbell; held under HwRundown
 * like every other runtime BAR path. NetAdapterCx stops the queues before
 * D0Exit, so a refusal here is a backstop, not the expected path. */
BOOLEAN
AppleBcmWifiHwHasTxSpace(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw;
    PAPPLE_BCM_WIFI_RING ring;
    KIRQL oldIrql;
    BOOLEAN hasSpace = FALSE;

    if (Context == NULL)
        return FALSE;
    hw = &Context->Hardware;
    ring = hw->TxUnicastFlowRing.Live ? &hw->TxUnicastFlowRing : &hw->TxFlowRing;
    if (!ring->Live || ring->Virtual == NULL)
        return FALSE;

    if (TcmSelectedBackend(Context) ==
            (ULONG)APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE &&
        !(hw->DmaIndexMode && hw->FixedPcie2Verified)) {
        return TRUE;
    }

    KeAcquireSpinLock(&hw->SubmitLock, &oldIrql);
    if (ring->Live && ring->Virtual != NULL) {
        uint16_t next;
        AppleBcmWifiRingSyncFromDevice(Context, ring);
        next = (uint16_t)((ring->State.write_index + 1u) % ring->State.depth);
        hasSpace = (BOOLEAN)(next != ring->State.read_index);
    }
    KeReleaseSpinLock(&hw->SubmitLock, oldIrql);
    return hasSpace;
}

BOOLEAN
AppleBcmWifiHwSubmitPreparedTransmitEx(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                       ULONG FrameLength, BOOLEAN RingDoorbell)
{
    BOOLEAN submitted;

    if (!AppleBcmWifiHwAccessBegin(Context))
        return FALSE;
    submitted = AppleBcmWifiHwSubmitPreparedTransmitHeld(Context, FrameLength,
                                                         RingDoorbell);
    AppleBcmWifiHwAccessEnd(Context);
    return submitted;
}

static BOOLEAN
AppleBcmWifiHwSubmitPreparedTransmitHeld(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                         ULONG FrameLength,
                                         BOOLEAN RingDoorbell)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    APPLE_BCM_WIFI_TX_POST post;
    ULONG bufferIndex;
    PUCHAR frame;
    uint64_t bounceIova;
    BOOLEAN isDhcp = FALSE;
    BOOLEAN isEapol = FALSE;
    BOOLEAN useUnicastRing;
    BOOLEAN submitted;
    PAPPLE_BCM_WIFI_RING targetRing;

    /* v59 EAPOL datapath trace: record every frame the OS hands us, its DA and
     * ethertype, and whether it is EAPOL (0x888E) -- BEFORE the flow-ring/length
     * gates below, so a frame dropped by those gates is still counted. This is
     * how we learn whether the 4-way handshake's M2/M4 ever leave the host. */
    bufferIndex = hw->TxNextBuffer % APPLE_BCM_WIFI_TX_BUFFER_COUNT;
    frame = hw->TxPoolVirtual == NULL
                ? NULL
                : hw->TxPoolVirtual +
                      (SIZE_T)bufferIndex * APPLE_BCM_WIFI_TX_BUFFER_SIZE;

    if (frame != NULL && FrameLength >= APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE) {
        struct apple_bcm_wifi_start_telemetry_v1 *t = &Context->StartTelemetry;
        uint32_t et = ((uint32_t)frame[12] << 8) | (uint32_t)frame[13];
        t->dp_tx_total++;
        t->dp_tx_last_ethertype = et;
        RtlCopyMemory(t->dp_tx_last_da, frame, 6);
        if (et == 0x888Eu) {
            t->dp_tx_eapol++;
            isEapol = TRUE;
        }
    }

    if (frame == NULL || !hw->TxFlowRing.Live || !hw->FirmwareRunning)
        return FALSE;
    /* An 802.3 frame must at least carry its own 14-byte header, which the
     * msgbuf descriptor copies inline. */
    if (FrameLength < APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE ||
        FrameLength > APPLE_BCM_WIFI_TX_BUFFER_SIZE)
        return FALSE;

    /* IPv4/UDP DHCP Discover or Request: correlate the exact msgbuf request
     * id with its firmware TX_STATUS rather than inferring success from the
     * host-side ring write. The bounds also cover variable IPv4 IHL. */
    if (FrameLength >= 14u + 20u + 8u && frame[12] == 0x08u &&
        frame[13] == 0x00u && (frame[14] >> 4) == 4u) {
        ULONG ipHeaderLength = (ULONG)(frame[14] & 0x0fu) * 4u;

        if (ipHeaderLength >= 20u &&
            FrameLength >= 14u + ipHeaderLength + 8u && frame[23] == 17u) {
            const UCHAR *udp = frame + 14u + ipHeaderLength;

            isDhcp = udp[0] == 0x00u && udp[1] == 0x44u &&
                     udp[2] == 0x00u && udp[3] == 0x43u;
        }
    }

    hw->TxBufferIsDhcp[bufferIndex] = 0;
    if (InterlockedExchange(&hw->TxBufferIsEapol[bufferIndex], 0) != 0) {
        if (InterlockedDecrement(&hw->PendingEapolTx) <= 0)
            KeSetEvent(&hw->EapolTxIdle, IO_NO_INCREMENT, FALSE);
    }
    bounceIova = hw->TxPoolIova +
                 (uint64_t)bufferIndex * APPLE_BCM_WIFI_TX_BUFFER_SIZE;

    RtlZeroMemory(&post, sizeof(post));
    post.Header.Type = APPLE_BCM_WIFI_MSG_TX_POST;
    post.Header.InterfaceIndex = 0;
    post.Header.RequestId = bufferIndex;
    /*
     * The descriptor carries the 14-byte Ethernet header INLINE and the
     * payload AFTER it by reference. brcmf_msgbuf_txflow() (msgbuf.c:727-756)
     * maps the skb at `skb->data + ETH_HLEN` and sets
     * `data_len = skb->len - ETH_HLEN`, i.e. the buffer the device fetches
     * must NOT repeat the header.
     *
     * This used to point the device at the start of the bounce buffer with
     * the full frame length, so every transmitted frame would have carried
     * its Ethernet header twice and been 14 bytes too long -- corrupt on the
     * wire, with nothing on the host side to notice.
     */
    RtlCopyMemory(post.EthernetHeader, frame,
                  APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE);
    /*
     * flags: FRAME_802_3 (0x01) in the low 3 bits, priority in bits 7:5
     * (msgbuf.c:62-65,747-749). A zero here is neither 802.3 nor 802.11 and
     * leaves the frame type unspecified. This driver has no per-packet
     * priority yet, so priority 0 (best effort) is sent explicitly.
     */
    post.Flags = APPLE_BCM_WIFI_PKT_FLAGS_FRAME_802_3;
    post.SegmentCount = 1;
    post.DataBufferAddress.Low =
        (uint32_t)((bounceIova + APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE) &
                   0xffffffffu);
    post.DataBufferAddress.High =
        (uint32_t)((bounceIova + APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE) >> 32);
    post.DataLength =
        (uint16_t)(FrameLength - APPLE_BCM_WIFI_ETHERNET_HEADER_SIZE);

    if (isEapol) {
        InterlockedExchange(&hw->TxBufferIsEapol[bufferIndex], 1);
        InterlockedIncrement(&hw->PendingEapolTx);
        KeClearEvent(&hw->EapolTxIdle);
    }

    useUnicastRing = (BOOLEAN)((frame[0] & 1u) == 0u && !isEapol &&
                               hw->TxUnicastFlowRing.Live);
    targetRing = useUnicastRing ? &hw->TxUnicastFlowRing : &hw->TxFlowRing;

    AppleBcmDartArenaWriteBarrier();
    submitted = AppleBcmWifiRingSubmitEx(Context, targetRing, &post,
                                         sizeof(post), RingDoorbell);
    if (!submitted && useUnicastRing && !hw->TxUnicastFlowRing.Live) {
        /* Unicast ring was detached concurrently (disconnect/roam); fall back
         * cleanly to the primary TX flow ring. */
        submitted = AppleBcmWifiRingSubmitEx(Context, &hw->TxFlowRing, &post,
                                             sizeof(post), RingDoorbell);
    }
    if (!submitted) {
        if (isEapol &&
            InterlockedExchange(&hw->TxBufferIsEapol[bufferIndex], 0) != 0) {
            if (InterlockedDecrement(&hw->PendingEapolTx) <= 0)
                KeSetEvent(&hw->EapolTxIdle, IO_NO_INCREMENT, FALSE);
        }
        return FALSE;
    }

    if (isDhcp) {
        hw->TxBufferIsDhcp[bufferIndex] = 1;
        Context->StartTelemetry.dhcp_tx_submitted++;
        Context->StartTelemetry.dhcp_tx_last_request_id = bufferIndex;
    }
    hw->TxNextBuffer++;
    return TRUE;
}

BOOLEAN
AppleBcmWifiHwSubmitPreparedTransmit(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                     ULONG FrameLength)
{
    return AppleBcmWifiHwSubmitPreparedTransmitEx(Context, FrameLength, TRUE);
}

VOID
AppleBcmWifiHwResetPendingEapolTx(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG i;

    for (i = 0; i < APPLE_BCM_WIFI_TX_BUFFER_COUNT; i++)
        InterlockedExchange(&hw->TxBufferIsEapol[i], 0);
    InterlockedExchange(&hw->PendingEapolTx, 0);
    KeSetEvent(&hw->EapolTxIdle, IO_NO_INCREMENT, FALSE);
}

VOID
AppleBcmWifiHwWaitPendingEapolTx(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                 ULONG TimeoutMs)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG waited;
    const ULONG stepMs = 5u;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL || !hw->FirmwareRunning)
        return;

    {
        ULONG64 start100ns = KeQueryInterruptTime();

        for (waited = 0; waited < TimeoutMs;
             waited = AppleBcmWifiElapsedMs(start100ns)) {
            LARGE_INTEGER timeout;

            if (InterlockedCompareExchange(&hw->PendingEapolTx, 0, 0) <= 0)
                return;
            KeClearEvent(&hw->EapolTxIdle);
            if (InterlockedCompareExchange(&hw->PendingEapolTx, 0, 0) <= 0) {
                KeSetEvent(&hw->EapolTxIdle, IO_NO_INCREMENT, FALSE);
                return;
            }
            timeout.QuadPart = -((LONGLONG)stepMs * 10 * 1000);
            (VOID)KeWaitForSingleObject(&hw->EapolTxIdle, Executive, KernelMode,
                                        FALSE, &timeout);
            if (InterlockedCompareExchange(&hw->PendingEapolTx, 0, 0) <= 0)
                return;
            waited = AppleBcmWifiElapsedMs(start100ns);
            if (!hw->InterruptSeen || waited >= 25u)
                AppleBcmWifiHwServiceRings(Context);
        }
    }

    if (InterlockedCompareExchange(&hw->PendingEapolTx, 0, 0) > 0) {
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "pending EAPOL TX count=%ld did not drain within %lu ms before "
               "cipher-key install; continuing\n",
               hw->PendingEapolTx, TimeoutMs);
    }
}

PUCHAR
AppleBcmWifiHwGetTxBuffer(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG bufferIndex;

    if (hw->TxPoolVirtual == NULL)
        return NULL;
    bufferIndex = hw->TxNextBuffer % APPLE_BCM_WIFI_TX_BUFFER_COUNT;
    return hw->TxPoolVirtual +
           (SIZE_T)bufferIndex * APPLE_BCM_WIFI_TX_BUFFER_SIZE;
}

/* ==========================================================================
 * Teardown
 * ========================================================================== */

VOID
AppleBcmWifiHwStop(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    PAPPLE_BCM_WIFI_HARDWARE hw = &Context->Hardware;
    ULONG index;

    /* With the BAR gate closed (ReleaseHardware after D0Exit) the function
     * is in D3hot: the mask and ack below would be the read that aborts, and
     * D0Exit already ran them while it was still in D0. With the gate open,
     * config space must still agree that the function is in D0 and decoding
     * -- a surprise-removed or reset function fails that proof, and then
     * only the host-side state below is torn down. */
    if (hw->ChipIdentified && Context->Bar0 != NULL &&
        !AppleBcmWifiHwBarGateIsClosed(Context) &&
        AppleBcmWifiFunctionDecodePermitsBarAccess(
            AppleBcmWifiHwProveFunctionDecodes(Context))) {
        /* Mask, then acknowledge whatever is latched, exactly as
         * brcmf_pcie_release_irq() does on the way out (pcie.c:993-1017). */
        ULONG latched = 0;

        (VOID)Pcie2Write32(Context, hw->Reg.MailboxMask, 0);
        /* Acknowledge only what was actually READ. Feeding a refused read's
         * fabricated 0 back into the acknowledge write would have written a
         * value the hardware never reported. */
        if (Pcie2Read32(Context, hw->Reg.MailboxInt, &latched))
            (VOID)Pcie2Write32(Context, hw->Reg.MailboxInt, latched);
    }

    HW_LOG(DPFLTR_INFO_LEVEL,
           "stopping: interrupts-claimed=%ld spurious=%ld dpcs=%ld "
           "polled-fallback=%d rx-posted=%lu\n",
           hw->InterruptsClaimed, hw->InterruptsSpurious, hw->DpcRuns,
           hw->PolledFallbackActive, hw->RxPostedCount);

    for (index = 0; index < APPLE_BCM_WIFI_COMMON_RING_COUNT; index++)
        hw->CommonRings[index].Live = FALSE;
    hw->TxFlowRing.Live = FALSE;
    hw->TxFlowRingLive = FALSE;
    hw->TxUnicastFlowRing.Live = FALSE;
    hw->TxUnicastFlowRingLive = FALSE;
    hw->TxUnicastFlowRingDeleted = FALSE;
    hw->TxUnicastFlowRingCreated = FALSE;
    hw->TxUnicastFlowRing.Virtual = NULL;
    hw->TxUnicastFlowRing.Iova = 0;
    RtlZeroMemory(hw->TxUnicastBssid, sizeof(hw->TxUnicastBssid));
    RtlZeroMemory(hw->TxUnicastSourceMac, sizeof(hw->TxUnicastSourceMac));
    hw->RingsLive = FALSE;
    hw->HostReady = FALSE;
    hw->FirmwareRunning = FALSE;
    AppleBcmWifiHwResetPendingEapolTx(Context);
    /* The DMA index buffer is an arena sub-allocation; it dies with the
     * arena the caller is about to hand back. Drop the mode and the pointer
     * NOW so no late accessor call can dereference freed memory -- the
     * accessor refuses on NULL by construction. */
    hw->DmaIndexMode = FALSE;
    hw->DmaIndexSize = 0;
    hw->IndexBufferVirtual = NULL;
    hw->IndexBufferIova = 0;
    hw->IndexBufferSize = 0;
    /* The aperture proof dies with the mapping it was about. Anything that
     * runs after this and wants TCM must prove it again. */
    hw->TcmDecodeProven = FALSE;
}

/*
 * THE RELEASE-TIME QUIESCE (0.69.0.0). Leave function 0 RESET, not merely
 * abandoned.
 *
 * WHY. AppleBcmWifiHwStop() masks the mailbox and marks the host-side ring
 * state dead, but the WLAN firmware itself keeps running -- the CA7 was
 * released and nothing ever takes that back. EvtDeviceReleaseHardware then
 * hands the DART arena back, so a still-mastering function 0 is left issuing
 * DMA against retracted SID-1 mappings until the NEXT attach's SSRESET
 * finally kills it -- and if no next attach comes (disable, driver update),
 * indefinitely, faulting into the DART domain it SHARES with Bluetooth.
 *
 * THE REFERENCE DOES NOT DO THIS. brcmf_pcie_remove() (pcie.c:2947-2989)
 * ends with brcmf_pcie_reset_device() at pcie.c:2977, and the .reset bus op
 * brcmf_pcie_reset() (pcie.c:1704-1736) does the same at pcie.c:1721 --
 * teardown's LAST device access is the same scoped SSRESET attach runs, so
 * a fresh start never depends on what the old instance left behind, and the
 * interval between lives is spent in reset, not mid-master.
 *
 * SAFETY. Function-0-scoped BY THE SAME CONSTRUCTION as the attach reset:
 * this is the identical AppleBcmWifiHwWatchdogReset() sequence (rev>=65
 * SSRESET, F0-only mask on this PCIe2 rev-74 part, pcie.c:770-772), only the
 * telemetry destination differs. Bluetooth's function 1 is untouched.
 * Running it on a LIVE firmware is the attach path's proven case: on a cold
 * boot the attach SSRESET lands on iBoot's still-running firmware every
 * single start. Every device access it makes is a config-space transaction
 * (root-complex terminated, cannot abort) or a windowed BAR0 backplane
 * access -- the route AppleBcmWifiHwIdentify() proved THIS start, which is
 * why ChipIdentified is a hard precondition. No BAR2/TCM access is made.
 *
 * FAIL-CLOSED. Every missing precondition is a recorded refusal that issues
 * NO device access at all; a failure partway is recorded and teardown
 * continues, because the next attach's own SSRESET recovers from exactly
 * this state (it is the state every cold boot starts from). VOID on purpose:
 * nothing in teardown may turn a quiesce failure into a stuck devnode.
 *
 * ORDERING. Must run AFTER AppleBcmWifiHwStop() (mailbox masked, poll timer
 * gone) and BEFORE AppleBcmWifiReleaseDartClient() -- the whole point is
 * that the firmware is dead before its IOVAs vanish. Stricter than the
 * reference, which frees its DMA buffers first (pcie.c:1719-1721); on this
 * platform the arena lives in a DART domain shared with the OTHER function,
 * so the conservative order is the only defensible one.
 */
/*
 * The config-space proof that the function is in D0 and decoding memory,
 * taken immediately before the quiesce reset's first BAR0 access. Config
 * cycles are root-complex terminated and safe in D3hot; this is the one
 * question that can be asked of a function without risking the abort the
 * answer is meant to prevent. Fills the v76 receipt either way.
 */
uint32_t
AppleBcmWifiHwProveFunctionDecodes(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ULONG vendorDevice = 0xffffffffu;
    ULONG commandStatus = 0xffffffffu;
    ULONG pmcsr = 0xffffffffu;
    ULONG pmCapability = 0;
    BOOLEAN pmcsrValid = FALSE;
    uint32_t verdict;

    if (!NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_VENDOR_DEVICE, &vendorDevice)) ||
        !NT_SUCCESS(AppleBcmWifiConfigRead32(
            Context, APPLE_BCM_WIFI_PCI_CFG_COMMAND_STATUS, &commandStatus))) {
        verdict = (uint32_t)APPLE_BCM_WIFI_FUNCTION_DECODE_CONFIG_UNREADABLE;
    } else {
        if (NT_SUCCESS(AppleBcmWifiHwFindPciCapability(
                Context, APPLE_BCM_WIFI_PCI_CAP_ID_POWER_MANAGEMENT,
                &pmCapability)) &&
            NT_SUCCESS(AppleBcmWifiConfigRead32(Context, pmCapability + 4u,
                                                &pmcsr)))
            pmcsrValid = TRUE;
        verdict = AppleBcmWifiClassifyFunctionDecode(
            (uint32_t)vendorDevice, (uint32_t)commandStatus,
            pmcsrValid ? 1 : 0, (uint32_t)pmcsr);
    }
    Context->StartTelemetry.release_decode_verdict = verdict;
    Context->StartTelemetry.release_decode_command_status =
        (uint32_t)commandStatus;
    Context->StartTelemetry.release_decode_pmcsr = (uint32_t)pmcsr;
    return verdict;
}

VOID
AppleBcmWifiHwQuiesceForRelease(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context,
                                ULONG Site)
{
    uint32_t state;
    uint32_t verdict;
    NTSTATUS status;

    Context->QuiesceSiteThisStart = Site;
    Context->StartTelemetry.release_quiesce_site = (uint32_t)Site;
    state = AppleBcmWifiReleaseQuiescePreconditions(
        Context->Hardware.ChipIdentified ? 1 : 0, Context->Bar0 != NULL,
        Context->BusInterfaceAcquired ? 1 : 0,
        AppleBcmWifiHwBarGateIsClosed(Context) ? 1 : 0);
    if (state != APPLE_BCM_WIFI_RELEASE_QUIESCE_ATTEMPTED) {
        /* A refusal is a real outcome: nothing was proven this start, or the
         * function has already left D0, so nothing is touched, and the
         * record says exactly which proof was missing. */
        Context->StartTelemetry.release_quiesce_state = state;
        AppleBcmWifiHwPublishTelemetryAtSite(
            Context, APPLE_BCM_WIFI_PUBLISH_SITE_RELEASE_HARDWARE, FALSE);
        HW_LOG(DPFLTR_WARNING_LEVEL,
               "release quiesce refused (state 0x%02lx, site %lu): a "
               "precondition the reset's own bus accesses depend on is gone; "
               "leaving the device for the next attach reset\n",
               (ULONG)state, Site);
        return;
    }

    /* The WDF callback order says the function is in D0 here; config space
     * is asked to agree before BAR0 is touched. A function that is not in D0
     * or not decoding would turn the reset's first windowed read into the
     * external abort this whole path exists to avoid. */
    verdict = AppleBcmWifiHwProveFunctionDecodes(Context);
    if (!AppleBcmWifiFunctionDecodePermitsBarAccess(verdict)) {
        state |= APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NOT_DECODING;
        Context->StartTelemetry.release_quiesce_state = state;
        AppleBcmWifiHwPublishTelemetryAtSite(
            Context, APPLE_BCM_WIFI_PUBLISH_SITE_RELEASE_HARDWARE, TRUE);
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "release quiesce refused at site %lu: config space says the "
               "function is not decoding (verdict %lu, command/status "
               "0x%08lx, PMCSR 0x%08lx); no BAR access issued\n",
               Site, (ULONG)verdict,
               (ULONG)Context->StartTelemetry.release_decode_command_status,
               (ULONG)Context->StartTelemetry.release_decode_pmcsr);
        return;
    }

    /* Stamp-and-flush BEFORE the reset: it performs windowed backplane
     * READS, and the fabric-asymmetry doctrine (the v43 note) says any rung
     * that precedes a read must be durable first, so a teardown that dies
     * inside the reset leaves ATTEMPTED with neither verdict bit. */
    Context->StartTelemetry.release_quiesce_state = state;
    AppleBcmWifiHwPublishTelemetryAtSite(
        Context, APPLE_BCM_WIFI_PUBLISH_SITE_RELEASE_HARDWARE, TRUE);

    status = AppleBcmWifiHwWatchdogReset(
        Context, APPLE_BCM_WIFI_WATCHDOG_SLOT_RELEASE);
    Context->StartTelemetry.release_quiesce_status = (int32_t)status;
    state |= NT_SUCCESS(status) ? APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_RAN
                                : APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_FAILED;
    Context->StartTelemetry.release_quiesce_state = state;
    AppleBcmWifiHwPublishTelemetryAtSite(
        Context, APPLE_BCM_WIFI_PUBLISH_SITE_RELEASE_HARDWARE, FALSE);
    if (NT_SUCCESS(status))
        HW_LOG(DPFLTR_INFO_LEVEL,
               "release quiesce complete at site %lu: function 0 left in "
               "post-SSRESET reset, firmware no longer mastering; DART "
               "handback is now safe\n",
               Site);
    else
        HW_LOG(DPFLTR_ERROR_LEVEL,
               "release quiesce reset failed (0x%08lx) at site %lu; teardown "
               "continues and the next attach SSRESET is the recovery\n",
               status, Site);
}

/* ==========================================================================
 * The BAR access gate and the runtime rundown (0.149.0.0). Contract: the
 * HwBarGateClosed comment in AppleBcmWifi.h and the prototypes in
 * AppleBcmWifiHardware.h.
 * ========================================================================== */

BOOLEAN
AppleBcmWifiHwAccessBegin(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    /* The flag tests are only a fast path; the rundown acquire is the real
     * check. Once ExWaitForRundownProtectionRelease has started, every
     * acquire fails, so nothing new can start under a draining D0Exit. */
    if (ReadAcquire(&Context->HwClosing) != 0 ||
        ReadAcquire(&Context->HwBarGateClosed) != 0)
        return FALSE;
    return ExAcquireRundownProtection(&Context->HwRundown) ? TRUE : FALSE;
}

VOID
AppleBcmWifiHwAccessEnd(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    ExReleaseRundownProtection(&Context->HwRundown);
}

BOOLEAN
AppleBcmWifiHwClosing(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    return ReadAcquire(&Context->HwClosing) != 0 ? TRUE : FALSE;
}

BOOLEAN
AppleBcmWifiHwBarGateIsClosed(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    return ReadAcquire(&Context->HwBarGateClosed) != 0 ? TRUE : FALSE;
}

VOID
AppleBcmWifiHwDrainAccessors(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    (VOID)InterlockedExchange(&Context->HwClosing, 1);
    if (!Context->HwRundownWaited) {
        ExWaitForRundownProtectionRelease(&Context->HwRundown);
        Context->HwRundownWaited = TRUE;
    }
}

VOID
AppleBcmWifiHwCloseBarGate(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    /* Never close under a holder: a holder that passed the gate check just
     * before the close would otherwise go on to touch a function that is
     * about to leave D0. */
    AppleBcmWifiHwDrainAccessors(Context);
    (VOID)InterlockedExchange(&Context->HwBarGateClosed, 1);
}

BOOLEAN
AppleBcmWifiHwReopenBarGate(PAPPLE_BCM_WIFI_DEVICE_CONTEXT Context)
{
    BOOLEAN wasClosed = (ReadAcquire(&Context->HwBarGateClosed) != 0 ||
                         ReadAcquire(&Context->HwClosing) != 0)
                            ? TRUE
                            : FALSE;

    /* Re-arm the rundown before anything can pass the flags again. */
    if (Context->HwRundownWaited) {
        ExReInitializeRundownProtection(&Context->HwRundown);
        Context->HwRundownWaited = FALSE;
    }
    (VOID)InterlockedExchange(&Context->HwClosing, 0);
    (VOID)InterlockedExchange(&Context->HwBarGateClosed, 0);
    return wasClosed;
}
