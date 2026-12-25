/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_WIFI_TELEMETRY_H
#define APPLE_BCM_WIFI_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

/*
 * Structured start telemetry for AppleBcmWifi, modeled on the two existing
 * driver conventions in this repository:
 *
 *   - drivers/AppleNvme/AppleNvmeTelemetry.h: a stable magic + versioned
 *     binary record.
 *   - drivers/AppleDisplay/AppleDisplayStartTelemetry.h: a fixed-width
 *     REG_BINARY record written under the device's registry key at each
 *     bring-up stage so a failure is diagnosable without a kernel debugger.
 *
 * AppleBcmWifi is a NetAdapterCx/WiFiCx WDF driver, not a StorPort miniport,
 * so there is no StorPortLogSystemEvent equivalent available to it; the
 * REG_BINARY-under-registry-key shape is the one that fits. Unlike the
 * AppleDisplay implementation, this one is written under PLUGPLAY_REGKEY_DRIVER
 * (the driver's own software key), not PLUGPLAY_REGKEY_DEVICE, and every
 * failure to open the key or write the value is logged via KdPrintEx rather
 * than swallowed by a bare `return;` -- see AppleBcmWifi.c
 * AppleBcmWifiPublishStartTelemetry(). A real defect was found in the
 * AppleDisplay implementation during this work (device-key open failure was
 * silent); this header and its writer are deliberately not a copy of that
 * mistake.
 */

#define APPLE_BCM_WIFI_TELEMETRY_SIGNATURE UINT32_C(0x54574241) /* "ABWT" */
/*
 * Versions 2 and 3 APPEND fields; neither ever moves or removes one. The
 * registry value name is deliberately unchanged so an existing decoder keeps
 * finding the record, and `size` (not the name) is what says how much is
 * there.
 *
 *   v1 = 168 bytes
 *   v2 = 184 bytes  (backplane_detail took over v1's reserved0 IN PLACE, plus
 *                    three appended fields)
 *   v3 = 256 bytes  (the sys_mem RAM-derivation block, appended 2026-08-01
 *                    after a live boot returned backplane_detail 23 with no
 *                    way to tell WHICH half of the check rejected the size)
 *  v50 = 2264 bytes (the WiFiCx exposure block, appended 2026-08-14 with
 *                    0.74.0.0: the negotiated firmware interface versions
 *                    ("join_ver"/"wlc_ver"/"scan_ver" + the "event_msgs_ext"
 *                    probe, feature.c:340-408 in the Asahi reference),
 *                    whether the SET_SSID fallback join was ever taken and
 *                    with what status, WHICH event-mask framing was written,
 *                    the adapter-exposure verdict (WiFiCx asked / refused /
 *                    created, with the NTSTATUS), the chanspecs/nmode/
 *                    vhtmode/he/rxchain/txchain capability-probe receipts,
 *                    the per-band decoded 20 MHz channel counts, and the
 *                    return status of EVERY WifiDeviceSet*Capabilities
 *                    call -- because "Windows shows no Wi-Fi interface" was
 *                    unattributable without knowing which of these six
 *                    steps was the one that never happened)
 *  v49 = 2176 bytes (the download-route and start-disposition receipts,
 *                    appended 2026-08-13 with 0.72.0.0: WHICH route carried
 *                    the firmware download's posted writes (direct BAR2 bulk
 *                    vs the windowed BAR0 backplane fallback), why the
 *                    direct route was or was not taken (the per-boot
 *                    one-word BAR2 decode proof included), how many bytes
 *                    went out and how long the writes took -- the boot-time
 *                    stall this version removes was ~750k windowed
 *                    per-word stores taking many seconds -- plus the
 *                    hardware layer's own verdict on how the start ended
 *                    (download failed / firmware up / GET_VERSION timeout /
 *                    transport alive) and the honest-failure action taken
 *                    on a GET_VERSION timeout, so a devnode can never again
 *                    read as OK over a transport that never answered)
 *  v48 = 2144 bytes (the DMA-index receipts, appended 2026-08-13 with
 *                    0.71.0.0: the v47 record -- every start gen 209-216 --
 *                    proved the firmware advertises SHARED_DMA_INDEX
 *                    (flags 0x78010007 bit16) and consumed NOTHING from a
 *                    control ring whose indices lived in TCM. 0.71 runs the
 *                    reference's host-memory indices (pcie.c:1412-1470);
 *                    this block records the mode decision, the four
 *                    ringinfo hostaddr IOVAs programmed, and the control
 *                    ring index triple at GET_VERSION submit and at
 *                    timeout, so the next boot shows whether the firmware
 *                    moved them)
 *  v47 = 2080 bytes (the GET_VERSION control-path receipts, appended
 *                    2026-08-13 with 0.70.0.0: gen 196 stopped at stage 13
 *                    STATUS_IO_TIMEOUT with the deepest record ever taken
 *                    and FOUR live explanations. The response-pool receipt,
 *                    both mailbox-data directions, every IOCTL_CMPLT's
 *                    trans id, the control ring's own drain count and the
 *                    two bare device indices at expiry make the next such
 *                    record name its cause instead of its candidates)
 *  v46 = 2000 bytes (the warm-restart receipt, appended 2026-08-08 with
 *                    0.69.0.0: whether THIS start was the device object's
 *                    first attach or a re-attach after ReleaseHardware, how
 *                    many attach-slot SSRESETs have completed on this
 *                    instance, and the full receipt of the NEW release-time
 *                    F0-scoped quiesce reset -- the brcmf_pcie_remove()
 *                    discipline (pcie.c:2977 calls the same
 *                    brcmf_pcie_reset_device() the attach path uses), so
 *                    teardown no longer hands the DART mappings back while
 *                    the firmware can still master DMA into them)
 *  v45 = 1960 bytes (the attach watchdog-reset receipt, the DAR-selected
 *                    doorbell registers and the host_cap write, appended
 *                    2026-08-08 with the 0.68.0.0 fixes: the rev>=65 scoped
 *                    SSRESET (pcie.c:767-788) replaces a bare watchdog=4
 *                    that reset NOTHING on this rev-75 ChipCommon, and each
 *                    of the three corrected decisions now records what was
 *                    actually programmed, so "not taken" is a value, never
 *                    an absence)
 *  v44 = 1920 bytes (the random seed, recorded in full, appended 2026-08-06
 *                    after the five-boot diff left the 0x100-byte seed as the
 *                    ONLY host-side input that varies per boot and is absent
 *                    from the record -- and signed boot completes 2-in-7
 *                    with byte-identical everything else)
 *  v43 = 1656 bytes (the download-entry ladder, appended 2026-08-06 after
 *                    gens 93 and 172 both stopped with publish_count 11,
 *                    last site DOWNLOAD_ENTRY, download_step 0 -- and the
 *                    span from that flush through the gate probes and the
 *                    2.27 MB windowed copy turned out to publish NOTHING,
 *                    so gate_state 0 had been read as "the gate never ran"
 *                    when it only meant "nothing published after the gate
 *                    started")
 *  v42 = 1640 bytes (the gate given a SECOND probe point and moved ahead of
 *                    the image copy, appended 2026-08-06 -- one address
 *                    cannot prove an aperture the m1n1 trace already showed
 *                    is live above RamBase and dead below it)
 *  v41 = 1624 bytes (the SECOND GATE for the backplane TCM route, appended
 *                    2026-08-06 after the disassembly put the bugcheck on an
 *                    ordinary windowed TCM read licensed by arithmetic alone
 *                    -- the backplane route relocated BAR2's abort rather
 *                    than avoiding it)
 *  v40 = 1592 bytes (the CA7 wrapper read a THIRD time, when the wait gives
 *                    up, appended 2026-08-06 after five failures split into
 *                    two modes -- wrote a verdict, or wrote nothing -- that
 *                    an identical release cannot explain)
 *  v39 = 1576 bytes (real elapsed wait time and the timeout actually in
 *                    force, appended 2026-08-06 after a five-record diff left
 *                    firmware_wait_ms as the ONLY differing field -- and it
 *                    turned out to be arithmetic over a loop counter, not a
 *                    clock)
 *  v38 = 1560 bytes (the shared flags and the host-ready receipt, appended
 *                    2026-08-06 after a cold boot produced a verifiably live
 *                    firmware that consumed nothing -- and datapath_step
 *                    HOST_READY_DONE turned out to prove only that the
 *                    branch was reached, not that the doorbell was written)
 *  v37 = 1544 bytes (the publish trajectory deepened to 32, appended
 *                    2026-08-06 after publish_count 25 against a 16-deep
 *                    window meant nine entries -- all of PrepareHardware --
 *                    had already been discarded from every trace read)
 *  v36 = 1528 bytes (the publish trajectory and the four retained
 *                    generation slots, appended 2026-08-06 after a retry
 *                    storm overwrote the only run that ever reached the
 *                    msgbuf layer -- on a device PnP retries, the
 *                    informative start is always the one destroyed first)
 *  v35 = 1512 bytes (the publish provenance, appended 2026-08-06 after v34's
 *                    own pre-doorbell flush produced a record whose
 *                    DOORBELL_ARMED bit was clear BECAUSE THE FLUSH RAN
 *                    FIRST -- and was read as the doorbell having failed)
 *  v34 = 1480 bytes (the msgbuf instrumentation, appended 2026-08-06 after
 *                    the radio came up and the FIRST command timed out --
 *                    rings built, GET_VERSION issued, no completion, and no
 *                    way to tell a doorbell the firmware never saw from a
 *                    completion nobody read)
 *  v33 = 1416 bytes (the post-release SRAM diff, appended 2026-08-06 after
 *                    the first fully clean failure: image verified in SRAM,
 *                    CA7 released with CPUHALT cleared, a full minute of
 *                    waiting, and the top-of-RAM word never moved)
 *  v32 = 1360 bytes (the download step marker, appended 2026-08-06 after the
 *                    backplane route carried the whole image and the record
 *                    still could not say what happened next -- the last
 *                    publish in the download sits 316 lines before its end)
 *  v31 = 1344 bytes (the cold-vs-warm receipt, appended 2026-08-06 after a
 *                    version that completed the download on a live install
 *                    and faulted on the next cold boot -- an asymmetry the
 *                    record could only be told about, never show)
 *  v30 = 1328 bytes (the real CA7 wrapper state either side of the release,
 *                    appended 2026-08-06 after m1n1 proved that wrapper is
 *                    live from cold -- which retires the "not attempted"
 *                    sentinel that had stood in for it since 0.20.0.0)
 *  v29 = 1296 bytes (the three-point BAR2 liveness bisection, appended
 *                    2026-08-06 after bare metal exonerated the device on
 *                    every axis and left "the aperture is closed somewhere
 *                    between the edge and the copy" as the only live claim,
 *                    with no way to say WHERE)
 *  v28 = 1264 bytes (the pre-copy re-edge receipts, appended 2026-08-06
 *                    after 0.41 proved the D0Entry edge completes, the
 *                    backplane reads all 23 banks, decode is proven -- and
 *                    the first BAR2 access still aborts, so the aperture is
 *                    opened and closed again before it is used)
 *  v27 = 1248 bytes (the unconditional sys_mem reset->up edge receipts,
 *                    appended 2026-08-06 after m1n1 measured the aperture
 *                    opening on that edge and proved 0.39's conditional
 *                    deassert performed no transition at all under Windows)
 *  v26 = 1232 bytes (the PCIe2 clock/power-domain sample block and the
 *                    pre-download flush, appended 2026-08-06 after a record
 *                    that stopped at stage 9 with tcm_gate NOT_REACHED turned
 *                    out to be unable to say whether the download had run)
 *  v25 = 1152 bytes (the forced D0 sys_mem decoder-rearm receipt, appended
 *                    2026-08-05 after hardware proved direct BAR2 starts
 *                    unbacked and the non-asserting FGC/CLK pulse plus
 *                    deassertion of an inherited reset restores it)
 *  v24 = 1128 bytes (the post-power-transition native-attach receipt,
 *                    appended 2026-08-05 after TCM worked in PrepareHardware
 *                    and disappeared at the first post-connect read)
 *  v23 = 1112 bytes (the native TCM sizing receipt, appended 2026-08-05 after
 *                    a cold start accepted the full posted firmware copy but
 *                    external-aborted on the first BAR2+RamBase read. The
 *                    required brcmf_pcie_attach() REG_BAR2_CONFIG write-back
 *                    is now unconditional and its exact value/path are
 *                    recorded.)
 *  v18 = 1048 bytes (the EROM address-descriptor capture and the pre-write
 *                    read sweep, appended 2026-08-02. v17 planned a route to
 *                    the firmware RAM from three inferences and no
 *                    measurement of this die; it turned out the die has been
 *                    publishing the answer in its own enumeration table on
 *                    every start, and the walk -- copied line for line from
 *                    brcmfmac -- was discarding it at chip.c:872. Parsing it
 *                    costs no bus transaction at all. The sweep exists
 *                    because two proven words never licensed 736 unproven
 *                    pages of posted writes.)
 *  v17 = 912 bytes  (the BAR-config descriptor and the BAR0 backplane route,
 *                    appended 2026-08-02. v16 settled that BAR2 cannot be
 *                    probed from inside Windows at all -- a read aborts, a
 *                    write wedges -- so this version stops trying to and
 *                    instead reads the endpoint's OWN description of what
 *                    BAR2 decodes (eight dwords, two independent paths, all
 *                    root-complex terminated) and plans a second route to the
 *                    firmware RAM that does not involve BAR2 in any way.)
 *  v16 = 736 bytes  (the teardown breadcrumb, appended 2026-08-01 after a
 *                    clean refusal was followed by an IRQL_NOT_LESS_OR_EQUAL
 *                    during PnP removal. The start path had complete
 *                    evidence and the unwind had none, so the stage had to be
 *                    inferred from a faulting address. Published at every
 *                    unwind step.)
 *  v15 = 704 bytes  (the config-space-only aperture evidence block, appended
 *                    2026-08-01 the same night v14 shipped. v14 proved the
 *                    granted length was never the constraint, and the posted
 *                    -write probe that was supposed to test the aperture HUNG
 *                    the machine -- so the safety property became "cannot
 *                    fail to complete", the probe was removed outright, and
 *                    every remaining observation is a root-complex-terminated
 *                    config read.)
 *  v14 = 664 bytes  (the TCM aperture decision block, appended 2026-08-01.
 *                    Everything needed to settle the BAR2 question in ONE
 *                    boot -- the length Windows granted, config 0x84, the
 *                    computed window, and the exact address the first store
 *                    would have gone to -- all recorded BEFORE any BAR2
 *                    transaction is attempted, and recorded whether or not
 *                    the store is ever issued.)
 *   v4 = 296 bytes  (the sys_mem coreinfo FIELD decode, appended 2026-08-01
 *                    the same day: v3 answered its question in one read --
 *                    coreinfo 0x08171800, a real value from a core that was
 *                    genuinely up -- and the answer was that the bank count
 *                    was being read out of the wrong bits entirely)
 *  v13 = 600 bytes  (the aperture-probe kill switch, appended 2026-08-01.
 *                    It first landed in v12's tail padding, leaving the size
 *                    unchanged at 592 -- which broke the diag generator's
 *                    size-to-version map and blocked every other driver's
 *                    layouts. Padded out to 600 so size and version stay in
 *                    bijection; that map is the tool's invariant.)
 *  v12 = 592 bytes  (the sizing-quirk kill switch, appended 2026-08-01:
 *                    the quirk is default-OFF and its use is recorded, plus a
 *                    cross-restart breadcrumb, because its damage surfaces on
 *                    the NEXT device start rather than the one that ran it)
 *  v11 = 576 bytes  (the TCM aperture sizing quirk, appended 2026-08-01:
 *                    upstream re-arms PCIe2 indirect config 0x4e0 at every
 *                    probe -- "BAR1 window may not be sized properly" -- and
 *                    this driver never did, which is why a 16 MB BAR decoded
 *                    2 MB and died exactly at RamBase)
 *  v10 = 568 bytes  (the posted-write aperture probe, appended 2026-08-01:
 *                    the aperture can be proven WITHOUT reading it, because
 *                    writes are posted and the endpoint records its refusal
 *                    in PCI Status)
 *   v9 = 560 bytes  (the vendor-window set and the image read-back,
 *                    appended 2026-08-01: fn0's BAR2_WINDOW is ZERO, so the
 *                    TCM aperture decodes nothing and the whole firmware
 *                    download was silently swallowed by posted writes)
 *   v8 = 528 bytes  (the BAR2-window block, appended 2026-08-01: the whole
 *                    TCM aperture dies at once after the signed release and
 *                    never returns, which is a lost window rather than
 *                    unmapped memory -- so the vendor config windows are
 *                    snapshotted and compared, and the ARM core's own
 *                    reset state is captured through BAR0, which lives)
 *   v7 = 496 bytes  (the mailbox gate, appended 2026-08-01: the endpoint
 *                    turned out to be ALIVE and target-aborting reads inside
 *                    its own BAR2, so TCM is no longer read without positive
 *                    evidence from a register block that still answers)
 *   v6 = 480 bytes  (the device-liveness block, appended 2026-08-01: v5
 *                    proved the signed path runs, and then the completion
 *                    poll took an external abort because the whole endpoint
 *                    had left the bus -- which v5 reported identically to
 *                    "firmware published nothing")
 *   v5 = 440 bytes  (the signed-boot block, appended 2026-08-01: v4's record
 *                    said "stage 10, firmware_status 0xC0000185" and nothing
 *                    else, and every one of the ten steps in
 *                    drivers/AppleBcmWifi/README.md's "Signed boot"
 *                    section was equally consistent with it. Three of them
 *                    turned out not to be implemented at all. From now on the
 *                    record names the substep, the path taken, every address
 *                    the trailer occupies, and the firmware's own 0x28-byte
 *                    verification area read straight back out of TCM)
 *
 * The v1 and v2 sizes are load-bearing: the telemetry layout contract
 * maps them back to a record version, so a short record is reported as an
 * older driver rather than mis-decoded.
 */
#define APPLE_BCM_WIFI_TELEMETRY_VERSION 76u
#define APPLE_BCM_WIFI_TELEMETRY_VALUE L"AppleBcmWifiStartTelemetryV1"

/*
 * Bring-up stage. Values are monotonically increasing along the sequence in
 * drivers/AppleBcmWifi/README.md; a driver instance that never gets
 * past APPLE_BCM_WIFI_STAGE_TRANSPORT_GATE never touched hardware.
 */
enum apple_bcm_wifi_stage {
    APPLE_BCM_WIFI_STAGE_NONE = 0,
    APPLE_BCM_WIFI_STAGE_DEVICE_ADD = 1,
    APPLE_BCM_WIFI_STAGE_TRANSPORT_GATE = 2,
    APPLE_BCM_WIFI_STAGE_RESOURCES_PARSED = 3,
    APPLE_BCM_WIFI_STAGE_BAR_MAPPED = 4,
    APPLE_BCM_WIFI_STAGE_BACKPLANE_IDENTIFIED = 5,
    APPLE_BCM_WIFI_STAGE_OTP_READ = 6,
    APPLE_BCM_WIFI_STAGE_MANIFEST_LOADED = 7,
    APPLE_BCM_WIFI_STAGE_DART_CLIENT_ACQUIRED = 8,
    APPLE_BCM_WIFI_STAGE_INTERRUPT_CREATED = 9,
    APPLE_BCM_WIFI_STAGE_FIRMWARE_DOWNLOADED = 10,
    APPLE_BCM_WIFI_STAGE_SHARED_MEMORY_READY = 11,
    APPLE_BCM_WIFI_STAGE_COMMON_RINGS_READY = 12,
    APPLE_BCM_WIFI_STAGE_GET_VERSION_COMPLETE = 13,
    APPLE_BCM_WIFI_STAGE_ADAPTER_CREATED = 14,
    APPLE_BCM_WIFI_STAGE_COMPLETE = 15,
};

/*
 * Sub-cause for a APPLE_BCM_WIFI_STAGE_BACKPLANE_IDENTIFIED failure.
 *
 * AppleBcmWifiHwIdentify() had SEVEN distinct ways to return
 * STATUS_DEVICE_CONFIGURATION_ERROR (0xC0000182) and the record could not
 * tell them apart -- which cost a full diagnosis cycle on 2026-07-31, where
 * the published record said only "stage 5, 0xC0000182" and the actual cause
 * (the EROM walk) had to be re-derived from source. Every exit from that
 * function now stamps one of these first.
 */
enum apple_bcm_wifi_backplane_detail {
    APPLE_BCM_WIFI_BACKPLANE_OK = 0,
    /* The windowed ChipCommon chipid read itself failed. */
    APPLE_BCM_WIFI_BACKPLANE_CHIPID_READ = 1,
    /* chipid decoded, but it is not a BCM4388. */
    APPLE_BCM_WIFI_BACKPLANE_CHIPID_NOT_4388 = 2,
    /* The ChipCommon eromptr register read failed. */
    APPLE_BCM_WIFI_BACKPLANE_EROMPTR_READ = 3,
    /* eromptr read back as 0 or 0xffffffff. */
    APPLE_BCM_WIFI_BACKPLANE_EROMPTR_INVALID = 4,
    /* The windowed bulk read of the EROM snapshot failed. */
    APPLE_BCM_WIFI_BACKPLANE_EROM_READ = 5,
    /* The EROM parsed, but produced no cores at all. */
    APPLE_BCM_WIFI_BACKPLANE_EROM_EMPTY = 6,
    /* The EROM has no ChipCommon (0x800) core. */
    APPLE_BCM_WIFI_BACKPLANE_NO_CHIPCOMMON = 7,
    /* The EROM has no PCIe2 (0x83c) core. */
    APPLE_BCM_WIFI_BACKPLANE_NO_PCIE2 = 8,
    /* The EROM has neither an ARM CA7 (0x847) nor an ARM CR4 (0x83e). */
    APPLE_BCM_WIFI_BACKPLANE_NO_ARM = 9,
    /* The firmware RAM window does not fit inside the assigned BAR2. */
    APPLE_BCM_WIFI_BACKPLANE_RAM_WINDOW = 10,
    /*
     * The EROM parsed but places ChipCommon somewhere other than
     * SI_ENUM_BASE. That is the real evidence that the config-0x80 backplane
     * window is not doing what the driver believes, and it is a far stronger
     * test than the window register's own readback.
     */
    APPLE_BCM_WIFI_BACKPLANE_CHIPCOMMON_BASE_MISMATCH = 11,
    /*
     * ---- Appended 2026-07-31. Enum values only: the record struct below is
     * unchanged, so the v2 ABI (184 bytes, every v1 offset frozen) is
     * untouched and no version bump is warranted. ----
     */
    /*
     * config 0x80 did not read back the page base just written, even after
     * the one rewrite brcmf_pcie_select_core() performs. The access that
     * needed it was NOT issued.
     *
     * brcmfmac proceeds here (pcie.c:640-648) and this driver used to as
     * well. It no longer may: on this platform an MMIO read the endpoint does
     * not answer is an external abort that m1n1 traps, which stops the whole
     * guest. "Probably the right window" is not a basis for an access with
     * that blast radius, so an unverified window is now a refusal with a name
     * instead of a gamble. Bring-up stopping here is recoverable; a frozen
     * guest is not.
     */
    APPLE_BCM_WIFI_BACKPLANE_WINDOW_READBACK = 12,
    /*
     * A windowed access was rejected by AppleBcmWifiPlanWindowedAccess():
     * zero/oversized length, an access straddling the 4 KiB window, or a BAR0
     * shorter than one granule. Refused before any dereference.
     */
    APPLE_BCM_WIFI_BACKPLANE_WINDOW_OUT_OF_RANGE = 13,
    /*
     * This chip has no OTP region in brcmf_pcie_read_otp()'s table --
     * BCM4388 included, which is the expected case on J414s. NOT a failure:
     * bring-up continues with an empty OTP identity, exactly as brcmfmac
     * continues with devinfo->otp.valid == false.
     */
    APPLE_BCM_WIFI_BACKPLANE_OTP_CHIP_UNSUPPORTED = 14,
    /*
     * The chip does have an OTP region, but the core that region lives in was
     * not among the components the EROM walk enumerated, so its base address
     * is unknown. brcmfmac: "No OTP core" -> -ENODEV (pcie.c:2081-2084).
     */
    APPLE_BCM_WIFI_BACKPLANE_OTP_CORE_MISSING = 15,
    /*
     * ---- Appended 2026-08-01. Enum values only, again: the record struct
     * below is unchanged, so the v2 ABI (184 bytes, every v1 offset frozen)
     * is untouched and no version bump is warranted. ----
     *
     * The BAR2/TCM refusals. AppleBcmWifiPlanTcmAccess() is the single choke
     * point every TCM access goes through; these are its verdicts, in the
     * same order and with the same meanings as enum
     * apple_bcm_wifi_tcm_verdict, so a record can be read without the source.
     */
    /* BAR2 was never mapped, so there is no aperture to bound against. */
    APPLE_BCM_WIFI_BACKPLANE_TCM_UNMAPPED = 16,
    /* A zero-length TCM access, or one longer than the whole aperture. */
    APPLE_BCM_WIFI_BACKPLANE_TCM_BAD_LENGTH = 17,
    /*
     * offset + length ran past the BAR2 length PnP granted -- the length taken
     * from the TRANSLATED resource list, not from any constant. Refused before
     * any dereference.
     */
    APPLE_BCM_WIFI_BACKPLANE_TCM_OUT_OF_APERTURE = 18,
    /*
     * A TCM access was attempted before the RAM geometry had been derived from
     * the memory core and the memory core observed up.
     *
     * THIS IS THE 2026-07-31 FREEZE. The driver read TCM+0x4dfffc -- 4.87 MiB
     * inside its own 16 MiB BAR2 -- with the sys_mem core in whatever state
     * iBoot left it. The endpoint claims every address in a BAR it decodes and
     * answers what it does not back with an Unsupported Request, which is a
     * synchronous external abort here, which m1n1 traps, which stops the guest.
     * Fitting inside the aperture never made the access safe.
     */
    APPLE_BCM_WIFI_BACKPLANE_TCM_WINDOW_UNPROVEN = 19,
    /* Inside BAR2, but outside the RAM the memory core says it backs. */
    APPLE_BCM_WIFI_BACKPLANE_TCM_OUT_OF_RAM_WINDOW = 20,
    /*
     * The EROM has no memory core, so the RAM size cannot be derived at all.
     * brcmf_chip_get_raminfo() returns -ENOMEM here (chip.c:785-789).
     */
    APPLE_BCM_WIFI_BACKPLANE_NO_SYS_MEM = 21,
    /*
     * RETIRED at 0.9.0.0, and deliberately still defined: a record carrying
     * 22 dates the driver that wrote it to 0.8.0.0 or earlier. Nothing emits
     * it any more and 22 must never be reused.
     *
     * It meant "the memory core is present but not up (brcmf_chip_ai_iscoreup(),
     * chip.c:264-279), and this driver refuses to bring it up the way
     * brcmfmac does (chip.c:661-662), because fn1 of this device is the
     * Bluetooth controller and a memory-core reset might take it down".
     * That refusal collapsed two very different states into one code and was
     * the single thing blocking Wi-Fi on 2026-08-01. It is replaced by 26/27/28
     * below, which distinguish them. See AppleBcmWifiCore.h,
     * AppleBcmWifiPlanSysMemBringUp(), for the evidence that retired it.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_NOT_UP = 22,
    /*
     * The size derived from the memory core's bank registers is zero, or above
     * BRCMF_CHIP_MAX_MEMSIZE -- both of which brcmf_chip_get_raminfo() rejects
     * (chip.c:800-808).
     *
     * NARROWED at 0.10.0.0. Until then this code ALSO absorbed every other way
     * the derivation could fail -- an unreadable wrapper, an unreadable
     * coreinfo, a coreinfo that decoded to zero banks, a failed read inside
     * the bank walk -- because the caller stamped it for any callee failure
     * that had not already named itself. A live boot on 2026-08-01 came back
     * with 23 and no way to tell which of those had happened. They are now
     * 29/30/31/32, and 23 means what it says: the walk COMPLETED and the total
     * it produced was rejected by the bound. Which side of the bound it failed
     * is in ram_size_derived / ram_size_limit, and the whole derivation is in
     * the sys_mem_* fields.
     */
    APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMPLAUSIBLE = 23,
    /*
     * A firmware image carried a ramsize record ("SMAR" at +0x6c,
     * brcmf_pcie_adjust_ramsize(), pcie.c:1595-1614) that does not fit in the
     * granted BAR2. Mainline assigns it unconditionally; here that would be an
     * out-of-aperture write, so the download is refused instead.
     */
    APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMAGE_TOO_BIG = 24,
    /*
     * A latched-window BAR0 access (Pcie2Read32Latched /
     * Pcie2Write32Latched) was refused: the window was not latched, BAR0 was
     * shorter than one 4 KiB granule, or the offset ran past the granule.
     *
     * This code exists because the read used to return 0 on refusal, and 0 is
     * exactly what "no interrupt pending" looks like in MAILBOXINT. A refusal
     * that is indistinguishable from data is a refusal that produces a wrong
     * answer somewhere else, with nothing left pointing back at it.
     */
    APPLE_BCM_WIFI_BACKPLANE_LATCHED_ACCESS_REFUSED = 25,
    /*
     * NOT A FAILURE. The memory core was found HELD IN RESET, this driver
     * brought it up itself the way brcmf_chip_sysmem_ramsize() does
     * (chip.c:661-662), and bring-up succeeded. Stage 5 continued past it.
     *
     * A core in reset is executing nothing, so this bring-up could not have
     * disturbed Bluetooth whatever the die layout is; the reasoning and the
     * evidence are on AppleBcmWifiPlanSysMemBringUp() in AppleBcmWifiCore.h.
     *
     * This is stamped so a later boot can tell "the core came up because we
     * brought it up" apart from "the core was already up" (which leaves the
     * detail at 0). If stage 5 still fails with 26 present, the failure is
     * downstream of the bring-up, not in it.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BROUGHT_UP = 26,
    /*
     * REFUSED, and this is the narrowed successor to 22. The memory core is
     * NOT in reset -- RESET_CTL.RESET reads 0 -- but its IOCTL clock bits are
     * not the up pattern that brcmf_chip_ai_iscoreup() requires
     * ((IOCTL & (FGC|CLK)) == CLK, chip.c:272-273): FGC is forced on, or CLK
     * is gated off.
     *
     * A core out of reset may be serving something, and the mainline sequence
     * would ASSERT reset on it (brcmf_chip_ai_coredisable(), chip.c:363-375)
     * before bringing it back. That is the one shape of this operation that
     * could take Bluetooth's die down underneath a driver this one does not
     * own, so it is refused. Unlike 22 this is a genuinely unproven state, not
     * a blanket policy.
     *
     * If this appears on a real boot it is new information and worth a
     * register dump: iBoot leaving the memory core clock-gated but out of
     * reset has never been observed on this part.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_NOT_IN_RESET = 27,
    /*
     * The bring-up was authorised (the core WAS in reset) and it did not take:
     * either a wrapper write failed, or RESET_CTL would not clear inside the
     * 51 attempts brcmf_chip_ai_resetcore() allows (chip.c:459-467), or the
     * core still did not read as up afterwards.
     *
     * Distinct from 27 because the cause is the silicon or the access path,
     * not the policy: 27 means the driver would not try, 28 means it tried and
     * the core did not respond.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BRING_UP_FAILED = 28,
    /*
     * ---- Appended 2026-08-01, second pass. These four split up what code 23
     * used to swallow; see the note on 23. Enum values only -- but this pass
     * DOES bump the record, because it also appends the sys_mem_* fields
     * below (v2 184 bytes -> v3 256 bytes, every v1 and v2 offset frozen). ----
     */
    /*
     * The sys_mem WRAPPER read failed, so the bring-up decision could not even
     * be made. Nothing was issued to the core. This is an access-path failure
     * (AppleBcmWifiBackplaneRead32 refused or the read returned an error), not
     * a statement about the core.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_WRAPPER_UNREADABLE = 29,
    /*
     * The core is up (already, or after our bring-up) but its coreinfo
     * register at base+0x00 could not be read.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_COREINFO_UNREADABLE = 30,
    /*
     * coreinfo was read and decoded to ZERO SRAM banks, so the walk never ran
     * and the derived size would have been 0 by construction.
     *
     * THIS FIRED ON HARDWARE at 0.10.0.0, and it was right to: sys_mem_coreinfo
     * came back 0x08171800 -- neither 0x00000000 (register block silent) nor
     * 0xffffffff (address not decoded), so "anything else means the field
     * layout is wrong" was the surviving branch, and it was the correct one.
     * The fix is in AppleBcmWifiDecodeSysMemGeometry(). If this code appears
     * again, compare sys_mem_bank_count against sys_mem_bank_count_legacy and
     * sys_mem_core_revision: the layout gate is then what to doubt.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_COUNT_INVALID = 31,
    /*
     * The bank walk started and a bankidx write or bankinfo read failed part
     * way through. sys_mem_banks_read says which bank it died on and
     * sys_mem_bank_total holds the running sum up to that point.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_READ_FAILED = 32,
    /*
     * The bank count decoded to something non-zero, but the last index the
     * walk would use is at or above SYSMEM_BANKIDX_ROM_MASK (0x80,
     * sbsysmem.h:164) -- bit 7 of bankidx is a ROM selector, so such an index
     * does not name a bank, it changes what is being enumerated. Refusing is
     * the only safe reading: a partial walk would produce a plausible total
     * for the wrong memory. sys_mem_rom_bank_count + sys_mem_bank_count says
     * how far over it went.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_INDEX_OUT_OF_RANGE = 33,
    /*
     * The OTP region resolved and was read, and the TLV walk found no unique
     * SYS_VENDOR section in it. Added with the 4388 OTP window (asahi
     * pcie.c:2429-2433), which until 2026-08-01 was never read at all -- so
     * before that date the only possible OTP outcome on this part was
     * OTP_CHIP_UNSUPPORTED (14), which is exactly what the live record showed
     * alongside empty identity strings.
     *
     * Unlike upstream, this is NOT fatal here; see the comment at the refusal
     * in AppleBcmWifiReadWifiOtp(). Read it together with otp_first_words: an
     * all-ones region did not answer, an all-zero region answered empty.
     */
    APPLE_BCM_WIFI_BACKPLANE_OTP_PARSE_FAILED = 34,
    /*
     * An MMIO access was refused because the address was not naturally
     * aligned for the width being used. Added 2026-08-01 after driver
     * 0.12.0.0 bugchecked the machine at device start with
     * SYSTEM_THREAD_EXCEPTION_NOT_HANDLED (0x7E) /
     * STATUS_DATATYPE_MISALIGNMENT: a 32-bit store to BAR2 + 0x42a697, from
     * TcmZero() clearing the region between the firmware image and the
     * signed-boot trailer. tokara.trx is 2 270 871 bytes, so
     * RamBase + FirmwareLength is odd, and on ARM64 a BAR is Device memory
     * where that is a fault and not a slow access.
     *
     * Either of these appearing at all means a caller computed an address the
     * hardware cannot be asked for; the bring-up stops with a status instead
     * of taking the machine down.
     */
    APPLE_BCM_WIFI_BACKPLANE_ACCESS_MISALIGNED = 35,
    APPLE_BCM_WIFI_BACKPLANE_TCM_MISALIGNED = 36,
    /*
     * A TCM access was refused because nothing has yet PROVEN that the
     * endpoint decodes the address -- as opposed to TCM_WINDOW_UNPROVEN (32),
     * which means the RAM geometry itself was never derived.
     *
     * The distinction is the whole point. The window can be perfectly derived,
     * fit inside the aperture length Windows granted, and still be an address
     * the silicon answers with an Unsupported Request: MEASURED on this unit,
     * BAR2 is granted 16 MB, decodes [0, 0x1fffff], and dies at 0x200000 --
     * exactly RamBase. A read there is a synchronous external abort and a
     * bugcheck; a write there is swallowed silently. So "it fits" is not
     * permission, and this code names the gate that says so.
     *
     * Expected on every start where the posted-write probe is disabled, which
     * is the shipped default. Seeing it is the driver working, not failing.
     */
    APPLE_BCM_WIFI_BACKPLANE_TCM_DECODE_UNPROVEN = 37,
};

/*
 * Which gate the TCM aperture decision stopped at, recorded in tcm_gate.
 *
 * Read this FIRST in any record where firmware_status is non-zero and the
 * question is "why did the radio not start": it names, in one number, whether
 * the driver ever had permission to touch BAR2 and what withheld it.
 */
enum apple_bcm_wifi_tcm_gate {
    /* The download path never ran, so no decision was taken. */
    APPLE_BCM_WIFI_TCM_GATE_NOT_REACHED = 0,
    /* The plan was recorded (granted length, config 0x84, window, first
     * address) and the decision is below. */
    APPLE_BCM_WIFI_TCM_GATE_PLAN_RECORDED = 1,
    /* The RAM window was never derived from the memory core. */
    APPLE_BCM_WIFI_TCM_GATE_WINDOW_UNPROVEN = 2,
    /* The first address the download would write is outside the BAR2 length
     * the PnP arbiter granted. Purely arithmetic, decided with no bus
     * transaction of any kind. */
    APPLE_BCM_WIFI_TCM_GATE_OUTSIDE_GRANT = 3,
    /* The posted-write probe is disabled (the default), so no non-faulting
     * proof that the aperture decodes the window can exist. Refused having
     * touched BAR2 not at all. */
    APPLE_BCM_WIFI_TCM_GATE_PROBE_DISABLED = 4,
    /* The probe ran and the endpoint latched an error: the aperture does not
     * reach the RAM window. */
    APPLE_BCM_WIFI_TCM_GATE_PROBE_FAILED = 5,
    /* The probe ran clean. TCM access is permitted from here on. */
    APPLE_BCM_WIFI_TCM_GATE_DECODE_PROVEN = 6,
    /* Config space stopped answering while the probe was running, so the
     * verdict could not be read. Treated as a refusal. */
    APPLE_BCM_WIFI_TCM_GATE_PROBE_UNREADABLE = 7,
    /*
     * THE SHIPPED TERMINAL STATE from 0.25.0.0 onward. The driver reached the
     * aperture decision, recorded everything config space can tell it, and
     * refused -- because this build contains NO mechanism that could prove the
     * aperture decodes, on purpose.
     *
     * Gates 5, 6 and 7 can no longer occur: they belonged to the posted-write
     * probe, which HUNG the machine on 2026-08-01 (StartPending forever, no
     * bugcheck, power cycle) and was removed rather than defaulted off. They
     * keep their numbers because records carrying them exist.
     */
    APPLE_BCM_WIFI_TCM_GATE_PROBE_REFUTED = 8,
    /*
     * 0.27.0.0. BAR2 is still refused -- nothing changed there -- but the
     * BAR0 backplane route was planned and, if TcmBackplaneRoute was set,
     * probed. Read tcm_backplane_probe_stage next; it names which of the six
     * round-trip steps was reached.
     */
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_PLANNED = 9,
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_DISABLED = 10,
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_UNPLANNABLE = 11,
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_PROBE_FAILED = 12,
    /*
     * RENAMED from BACKPLANE_PROVEN (0.66.0.0), value unchanged -- records
     * carrying 13 exist and keep their meaning. Its only licence is
     * backend == BACKPLANE out of AppleBcmWifiSelectTcmBackend(): it is a
     * route SELECTION taken by arithmetic, not a probe result, and by 0.65
     * it was being leaned on as an execution marker while its name asserted
     * evidence it never gathered. The gathered evidence lives in
     * tcm_backplane_gate_state, and only after the two-ended gate runs.
     */
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_SELECTED = 13,
    /*
     * 0.28.0.0. The six-access round trip PASSED and then the pre-write read
     * sweep did not: some page of the RAM window between the two proven ends
     * could not be prepared. Read tcm_backplane_sweep_done and
     * tcm_backplane_sweep_last_address -- the download was never issued, and
     * that is the sweep doing its job.
     */
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_SWEEP_FAILED = 14,
    /*
     * 0.40.0.0. The direct-BAR2 route was selected by arithmetic and then
     * REFUSED, because nothing has proven the endpoint decodes the address
     * and the registry has not armed the destructive attempt. This is the
     * shipped default and it is a healthy outcome: the devnode gets a
     * problem code, the machine keeps running, and the record is readable
     * over SSH afterwards -- which "external abort at BAR2 + RamBase" is not.
     */
    APPLE_BCM_WIFI_TCM_GATE_DIRECT_NOT_ARMED = 15,
};

/*
 * HOW FAR THE BAR0-WINDOW ROUND TRIP GOT (0.27.0.0).
 *
 * The probe is six accesses in a fixed order, and every one of them is
 * published to the registry BEFORE it is issued. That ordering is the entire
 * point: the second, fourth and sixth accesses are READS, and a
 * BAR0-windowed read of a backplane address nothing answers is a synchronous
 * external abort -- a bugcheck in a driver thread. If this record survives
 * with stage N, the access that killed the boot is stage N+1, and there is no
 * inference from a faulting address involved.
 *
 * SAVED is the pre-probe contents of the word, captured so the probe can put
 * the RAM back exactly as it found it. It is also the first thing to read on
 * a record that reaches READ_LOW_1: a saved value of 0xffffffff on both words
 * means the window was pointing at nothing that answers with data, which is a
 * different diagnosis from a value that simply does not round-trip.
 */
/*
 * HOW FAR THE SIZING QUIRK GOT. Written to the registry BEFORE each access,
 * so the value survives a bugcheck and the NEXT start can say which access
 * killed the previous one. The three accesses are not equally risky and that
 * is the whole reason for the split: steps 1 and 2 are a CONFIGADDR write and
 * a CONFIGDATA read, which AppleBcmWifiHwReadBar2ConfigReadOnly() already
 * performs eight times unconditionally on every start. Step 3, the
 * write-back, is the only genuinely new operation in the whole quirk.
 */
enum apple_bcm_wifi_sizing_quirk_step {
    APPLE_BCM_WIFI_SIZING_STEP_NOT_STARTED = 0,
    APPLE_BCM_WIFI_SIZING_STEP_SELECT_REGISTER = 1,
    APPLE_BCM_WIFI_SIZING_STEP_READ_BEFORE = 2,
    /* THE NEW OPERATION. A record whose prior_step is 3 means the machine
     * died on the write-back and this route should be abandoned. */
    APPLE_BCM_WIFI_SIZING_STEP_WRITE_BACK = 3,
    APPLE_BCM_WIFI_SIZING_STEP_RESELECT_REGISTER = 4,
    APPLE_BCM_WIFI_SIZING_STEP_READ_AFTER = 5,
    APPLE_BCM_WIFI_SIZING_STEP_COMPLETE = 6,
};

/* What TcmApertureSizingQuirk permits. */
enum apple_bcm_wifi_sizing_quirk_level {
    /* THE DEFAULT. Nothing is issued. */
    APPLE_BCM_WIFI_SIZING_LEVEL_OFF = 0,
    /* Select the register and read it. Strictly a subset of what the
     * unconditional read-only pass already does, and therefore the arm that
     * should be provably safe. */
    APPLE_BCM_WIFI_SIZING_LEVEL_PROBE = 1,
    /* Additionally write the value back -- brcmf_pcie_attach()'s actual
     * quirk, and the only genuinely new access. */
    APPLE_BCM_WIFI_SIZING_LEVEL_WRITE_BACK = 2,
};

enum apple_bcm_wifi_backplane_probe_stage {
    /* The probe never ran: either the route is disabled (the default) or the
     * plan did not produce two legal addresses. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_NOT_RUN = 0,
    /* Both addresses planned, telemetry published, nothing issued yet. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_ARMED = 1,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_LOW = 2,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_HIGH = 3,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_WRITTEN = 4,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_READ = 5,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_WRITTEN = 6,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_READ = 7,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_RESTORED = 8,
    /* Both words round-tripped both patterns and were put back. The route is
     * proven for this start only; it is re-proven at every start, because a
     * proof carried across a PnP retry is a proof about a device state that no
     * longer exists. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_PROVEN = 9,
    /* A window move or a config access failed, so no MMIO was issued. This is
     * the harmless failure: it means the driver refused, not that the chip
     * did. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_WINDOW_FAILED = 10,
    /* Every access completed and the data did not match. The backplane
     * answered -- with the wrong value -- so TcmBackplaneBase is wrong or the
     * RAM is not there. Compare the readback fields against the patterns. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_MISMATCH = 11,
    /*
     * 0.28.0.0. The round trip passed and the pre-write read sweep is in
     * flight. A record left at this stage means a page of the RAM window
     * killed the boot with a read -- which is the survivable direction, and
     * tcm_backplane_sweep_last_address names the last page that answered.
     */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_SWEEPING = 12,
    /* The sweep was refused by the driver (a window move that would not read
     * back). No MMIO was issued at the failing page. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_SWEEP_FAILED = 13,
    /* Every page of the RAM window answered a read. The download may write
     * to pages that are all known to be backed. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_SWEPT = 14,
};

/*
 * WHERE THE UNWIND GOT TO. Published at EVERY step, so a stop that happens
 * during teardown leaves the last completed step in the registry instead of
 * making it inferable only from a faulting address.
 *
 * WHY THIS EXISTS. 0.24.0.0 refused cleanly, PnP removed the devnode, and the
 * machine then took an IRQL_NOT_LESS_OR_EQUAL (0xA) reading a stale pointer
 * at DISPATCH_LEVEL with the devnode already Removed. The refuse-and-unwind
 * path is newer and far less travelled than the success path, and on this
 * bench it runs constantly, because a devnode restart is the fastest way to
 * exercise the driver -- so it gets the same evidence treatment the start
 * path already has.
 *
 * A record whose teardown_stage is RELEASE_COMPLETE has finished unwinding;
 * anything less names the step that was in progress.
 */
enum apple_bcm_wifi_teardown_stage {
    APPLE_BCM_WIFI_TEARDOWN_NONE = 0,
    /* PrepareHardware's OWN unwind, taken when it refuses. */
    APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNWIND = 1,
    APPLE_BCM_WIFI_TEARDOWN_PREPARE_DART_RELEASED = 2,
    APPLE_BCM_WIFI_TEARDOWN_PREPARE_BUS_RELEASED = 3,
    APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNMAPPED = 4,
    /* EvtDeviceReleaseHardware, which the framework runs AFTER a failed
     * EvtDevicePrepareHardware as well as after a successful one. */
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_ENTERED = 5,
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_HW_STOPPED = 6,
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_DART_RELEASED = 7,
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_BUS_RELEASED = 8,
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_UNMAPPED = 9,
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE = 10,
    /*
     * APPENDED in v46, so the VALUE is out of sequence ON PURPOSE: it
     * executes between RELEASE_HW_STOPPED (6) and RELEASE_DART_RELEASED (7).
     * Renumbering the existing values would silently re-teach every decoder
     * that already learned 7 = DART_RELEASED, which is the exact bug class
     * the append-only rule exists to prevent. Stamped after the release-time
     * F0-scoped quiesce reset has returned (ran, failed, or refused --
     * release_quiesce_state says which).
     */
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_QUIESCED = 11,
};

/*
 * What was STILL HELD when EvtDeviceReleaseHardware was entered. On the
 * refuse path PrepareHardware has already released everything, so a clean
 * refuse-and-unwind shows zero here; a non-zero value means the two paths
 * disagree about who owns what, which is the bug class that produces a
 * use-after-free during removal.
 */
#define APPLE_BCM_WIFI_TEARDOWN_HELD_BAR0 UINT32_C(0x00000001)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_BAR2 UINT32_C(0x00000002)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_DART UINT32_C(0x00000004)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_BUS_INTERFACE UINT32_C(0x00000008)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT UINT32_C(0x00000010)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_FIRMWARE_READY UINT32_C(0x00000020)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT_PHASE UINT32_C(0x00000040)

#define APPLE_BCM_WIFI_TELEMETRY_FLAG_SYNTHETIC UINT32_C(0x00000001)
#define APPLE_BCM_WIFI_TELEMETRY_FLAG_FIRMWARE_READY UINT32_C(0x00000002)
#define APPLE_BCM_WIFI_TELEMETRY_FLAG_MANIFEST_PRESENT UINT32_C(0x00000004)
#define APPLE_BCM_WIFI_TELEMETRY_FLAG_DART_CLIENT_ACTIVE UINT32_C(0x00000008)
#define APPLE_BCM_WIFI_TELEMETRY_FLAG_INTERRUPT_CONNECTED UINT32_C(0x00000010)

/*
 * One entry of the v69 (0.140.0.0) MLME journal -- a chronological record of
 * every decision the per-port MLME controller made about a firmware event or
 * an operation transition. Kept deliberately flat and 4-byte-aligned (no
 * 64-bit member) so its size is a hard 40 bytes on every ABI and the array
 * offset below is computable by hand. state_before/state_after are
 * APPLE_BCM_MLME_STATE values; operation is APPLE_BCM_MLME_JOURNAL_OP_*;
 * accepted_or_dropped is APPLE_BCM_MLME_ACCEPTED / _DROPPED; drop_reason is
 * APPLE_BCM_MLME_DROP_* (0 when accepted). firmware_event_sequence is the low
 * 32 bits of the monotonic per-event counter at the moment of the decision.
 */
struct apple_bcm_wifi_mlme_journal_entry {
    uint32_t firmware_event_sequence;   /* +0  low32 of FirmwareEventSequence  */
    uint32_t mlme_epoch;                /* +4  Epoch in force at the decision  */
    int32_t  firmware_status;           /* +8  event->status (-1 if none)      */
    int32_t  firmware_reason;           /* +12 event->reason (-1 if none)      */
    uint16_t port_id;                   /* +16 port the op/event applies to    */
    uint16_t firmware_event_type;       /* +18 event->event_code (0xffff none) */
    uint8_t  state_before;              /* +20 APPLE_BCM_MLME_STATE            */
    uint8_t  state_after;               /* +21 APPLE_BCM_MLME_STATE            */
    uint8_t  operation;                 /* +22 APPLE_BCM_MLME_JOURNAL_OP_*     */
    uint8_t  accepted_or_dropped;       /* +23 APPLE_BCM_MLME_ACCEPTED/_DROPPED*/
    uint8_t  drop_reason;               /* +24 APPLE_BCM_MLME_DROP_*           */
    uint8_t  event_bssid[6];            /* +25 BSSID the event carried         */
    uint8_t  target_bssid[6];           /* +31 current op's TargetBssid        */
    uint8_t  reserved[3];               /* +37 pad to a 40-byte, 4-aligned row */
};

/*
 * Fixed-width REG_BINARY record. Every field needed to diagnose a bring-up
 * failure offline (from nt!KdPrintCircularBuffer or the registry) without a
 * kernel debugger is explicit; nothing here requires re-deriving state from
 * the live driver object.
 */
struct apple_bcm_wifi_start_telemetry_v1 {
    /* 64-bit fields lead the struct so natural alignment inserts no
     * compiler padding anywhere; every offset below is load-bearing for the
     * _Static_assert and is exercised by the host test that round-trips
     * this struct through a byte buffer. */
    uint64_t bar0_physical_address;
    uint64_t bar2_physical_address;
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t stage;
    uint32_t flags;
    int32_t terminal_status;
    int32_t gate_status;
    int32_t resources_status;
    int32_t bar_status;
    int32_t backplane_status;
    int32_t otp_status;
    int32_t manifest_status;
    int32_t dart_status;
    int32_t interrupt_status;
    int32_t firmware_status;
    int32_t shared_memory_status;
    int32_t ring_status;
    int32_t get_version_status;
    int32_t adapter_status;
    uint32_t bar0_length;
    uint32_t bar2_length;
    uint32_t chip_id;
    uint32_t chip_revision;
    uint32_t max_flowrings;
    uint32_t shared_memory_version;
    uint32_t last_iovar_command;
    int32_t last_iovar_status;
    uint32_t last_event_code;
    uint32_t event_count;
    char wifi_module[8];
    char wifi_vendor[8];
    char wifi_version[8];
    char antenna_sku[8];
    /*
     * Everything from here down was APPENDED in version 2. Every field above
     * keeps the offset it had in version 1, so a decoder written against V1
     * still reads a V2 record correctly; `size` says how much is present.
     */
    /* enum apple_bcm_wifi_backplane_detail. Occupies what was reserved0. */
    uint32_t backplane_detail;
    /* Cores the EROM walk produced, and the eromptr it walked. Zero here with
     * backplane_detail == EROM_EMPTY means the pointer was readable but the
     * table held nothing. */
    uint32_t erom_core_count;
    uint32_t erom_pointer;
    /*
     * How many times config 0x80 failed to read back the value just written.
     * brcmf_pcie_select_core() (pcie.c:630-653) treats that readback as
     * advisory -- it rewrites once and proceeds -- so this driver does too,
     * and counts it here instead of aborting bring-up on it. A non-zero count
     * with a sane EROM means the readback is unreliable and nothing more.
     */
    uint32_t window_readback_mismatches;
    /* Was version 2's explicit tail padding, so that the struct's 8-byte
     * alignment inserted no IMPLICIT padding a decoder would have to guess at.
     * Version 3 appends past it, so it is now interior; it keeps its offset
     * and its name because a v2 record on disk still has it there. */
    uint32_t reserved1;

    /*
     * ---- Everything from here down was APPENDED in version 3 (2026-08-01).
     * Every field above keeps the offset it had in versions 1 and 2, and the
     * first field here sits at exactly 184 -- version 2's whole size -- which
     * the _Static_assert below pins. ----
     *
     * WHY THIS BLOCK EXISTS. The first live boot of the sys_mem bring-up gate
     * (0.9.0.0, J414s, BCM4388 chip_id 0x10044388 rev 4) got past the gate,
     * brought the memory core up out of reset, and then failed stage 5 with
     * backplane_detail 23 -- RAM_SIZE_IMPLAUSIBLE. That code could not say
     * whether the derived size was 0 or absurdly large, and the two point at
     * completely different fixes. Every input to and intermediate of
     * AppleBcmWifiDeriveSysMemRamSize() is therefore recorded, so ONE live
     * read settles it.
     *
     * All of these are zero unless the derivation actually reached them, and
     * they are written whether it succeeded or failed -- a successful
     * derivation leaves the same trail, which is what makes a later
     * disagreement diagnosable rather than a re-derivation.
     */
    /* The total the bank walk produced, i.e. the exact value the
     * `== 0 || > limit` check was applied to. Zero when the walk did not
     * complete -- use sys_mem_bank_total for the partial sum in that case. */
    uint32_t ram_size_derived;
    /* APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE, the bound it was compared against
     * (BRCMF_CHIP_MAX_MEMSIZE, chip.c:94 and :805-808). Recorded rather than
     * assumed by the decoder, so "the bound itself is wrong" stays a testable
     * proposition instead of a constant nobody can see. */
    uint32_t ram_size_limit;
    /* The sys_mem core addresses ACTUALLY used, as the EROM walk produced
     * them -- not the constants. m1n1's hardware-observed 4388 map says
     * base 0x18024000 / wrapper 0x18124000 (trace_wlan.py:470); a disagreement
     * here means the EROM walk, not the bank decode, is what to look at. */
    uint32_t sys_mem_base_address;
    uint32_t sys_mem_wrapper_address;
    /* The wrapper as first read, before any decision was taken. This is the
     * evidence the bring-up gate acted on: RESET_CTL bit 0 set means the core
     * was held in reset. */
    uint32_t sys_mem_ioctl_pre;
    uint32_t sys_mem_reset_ctl_pre;
    /* The wrapper re-read AFTER the bring-up. brcmf_chip_ai_iscoreup() wants
     * (IOCTL & (FGC|CLK)) == CLK and RESET_CTL.RESET clear (chip.c:271-275),
     * so ioctl_post == 0x1 with reset_ctl_post == 0 is a core that is really
     * up. Left zero when nothing was issued because the core was already up. */
    uint32_t sys_mem_ioctl_post;
    uint32_t sys_mem_reset_ctl_post;
    /* coreinfo as read from sys_mem base+0x00 (SYSMEMREGOFFS(coreinfo)). The
     * single most diagnostic word in this block: 0x00000000 or 0xffffffff mean
     * the register block is not answering with data at all. */
    uint32_t sys_mem_coreinfo;
    /*
     * The SRAM bank count the driver WALKED.
     *
     * The field's meaning -- "the count the walk actually used" -- is the same
     * in every version; the decode behind it is not, and that is the point of
     * recording it. v3 filled it from the SOCRAM SRNB field widened to five
     * bits, which reads 0 out of a real BCM4388 coreinfo. v4 fills it from the
     * sys_mem core's OWN field, selected by that core's revision. See
     * AppleBcmWifiDecodeSysMemGeometry() in AppleBcmWifiCore.h.
     */
    uint32_t sys_mem_bank_count;
    /* The bank count mainline's brcmf_chip_sysmem_ramsize() would have used:
     * (coreinfo & SRCI_SRNB_MASK) >> SRCI_SRNB_SHIFT, i.e. bits [7:4] of a
     * SOCRAM SRCI (chip.c:669). Kept, unchanged in meaning, because on this
     * part it is 0 and that number IS the diagnosis. */
    uint32_t sys_mem_bank_count_mainline;
    /* How many banks were actually read before the walk stopped. Equals
     * sys_mem_bank_count on a completed walk. */
    uint32_t sys_mem_banks_read;
    /* The running total in bytes, valid even for a partial walk. */
    uint32_t sys_mem_bank_total;
    /* The first four raw bankinfo words, exactly as read from base+0x40 after
     * writing the corresponding index to base+0x10. banksize =
     * ((bankinfo & 0x7f) + 1) * 8192 (chip.c:579-591), so 0x0000000f is a
     * 128 KiB bank and 0xffffffff is a register that is not answering. Four is
     * enough to tell a uniform bank array from garbage; the totals above cover
     * the rest. */
    uint32_t sys_mem_bankinfo0;
    uint32_t sys_mem_bankinfo1;
    uint32_t sys_mem_bankinfo2;
    uint32_t sys_mem_bankinfo3;
    /* Was version 3's explicit tail padding. Version 4 appends past it, so it
     * is now interior; it keeps its offset and its name because a v3 record on
     * disk still has it there. */
    uint32_t reserved2;

    /*
     * ---- Everything from here down was APPENDED in version 4. Every field
     * above keeps the offset it had in versions 1, 2 and 3, and the first
     * field here sits at exactly 256 -- version 3's whole size. ----
     *
     * WHY. v3 worked: it said, in one read, that the sys_mem core was up and
     * staying up, sitting where m1n1 said, answering with coreinfo
     * 0x08171800 -- and that both the four-bit and five-bit SOCRAM decodes
     * pulled 0 banks out of it. That falsified the register-not-answering
     * theory and left exactly one possibility: the wrong bits. It was. The
     * sys_mem core's coreinfo has its own layout, selected by ITS OWN
     * revision, and none of its fields overlap SOCRAM's.
     *
     * So the inputs to that selection, and every competing reading of the same
     * word, are recorded from now on. If the rev-12 fields are somehow wrong
     * too, the next record says so without another round of source archaeology.
     */
    /* The sys_mem core's revision, as the EROM walk reported it -- the value
     * that chose the layout (siutils.c:7045). m1n1 observed 12
     * (trace_wlan.py:470); if this reads something else, the layout choice is
     * the first thing to doubt, not the fields. */
    uint32_t sys_mem_core_revision;
    /* ROM banks, from the same coreinfo. They occupy the low bank indices and
     * the SRAM walk starts past them ("SW need to skip the ROM banks",
     * siutils.c:7043-7057). Expected 8 on this part. */
    uint32_t sys_mem_rom_bank_count;
    /* The first bank index the walk actually used, i.e. sys_mem_rom_bank_count.
     * Recorded separately so the record shows the index the hardware saw, not
     * a value a reader has to re-derive. */
    uint32_t sys_mem_first_bank_index;
    /* The same word read with the PRE-rev-12 sys_mem fields (SRNB bits [4:0],
     * ROMNB bits [9:5], sbsysmem.h:115-118). Recorded so the revision gate is
     * checkable from the record: if these are the sane pair and the new ones
     * are not, the gate is inverted. */
    uint32_t sys_mem_bank_count_legacy;
    uint32_t sys_mem_rom_bank_count_legacy;
    /* Four more raw bankinfo words, so eight consecutive banks are visible.
     * Combined with sys_mem_first_bank_index these are banks
     * [first, first+8), which is what shows whether the bank array is uniform
     * and whether the ROM/SRAM boundary landed where the count said. */
    uint32_t sys_mem_bankinfo4;
    uint32_t sys_mem_bankinfo5;
    uint32_t sys_mem_bankinfo6;
    uint32_t sys_mem_bankinfo7;
    /* Was version 4's explicit tail padding. Version 5 appends past it, so it
     * is now interior; it keeps its offset and its name because a v4 record on
     * disk still has it there. */
    uint32_t reserved3;

    /*
     * ---- Everything from here down was APPENDED in version 5 (2026-08-01).
     * Every field above keeps the offset it had in versions 1-4, and the first
     * field here sits at exactly 296 -- version 4's whole size. ----
     *
     * WHY THIS BLOCK EXISTS. The boot that motivated v3 and v4 finally got
     * all the way to stage 10 with gate/resources/bar/backplane/otp/manifest/
     * dart/interrupt all zero, and then failed with firmware_status
     * 0xC0000185 -- STATUS_IO_DEVICE_ERROR, meaning "the image was copied,
     * the CA7 was released, and nothing ever published a shared-info address
     * within 5000 ms".
     *
     * That single status is compatible with every one of the ten steps in
     * drivers/AppleBcmWifi/README.md's "Signed boot" section, and
     * reading the shipped source was the only way to discover that steps 5, 6
     * and 8 were not implemented and step 4 only half was. That is exactly the
     * cost this record exists to avoid, so the whole construction now reports
     * itself: which path ran, which substep refused, where every rTLV landed,
     * and -- the single most informative field here -- what the firmware's own
     * verification area says after the attempt.
     *
     * Everything below is zero on a driver that never reached the download.
     */
    /* enum apple_bcm_wifi_boot_path (AppleBcmWifiSignedBoot.h). 3 == SIGNED is
     * the only value this part should ever report; 2 == SEED_ONLY means the
     * signature was skipped, which is the silent fallback this driver now
     * refuses to make. */
    uint32_t firmware_boot_path;
    /* enum apple_bcm_wifi_signed_boot_step. 18 == COMPLETE on success; any
     * other non-zero value names the substep that refused, and is the first
     * thing to read when firmware_status is non-zero. */
    uint32_t firmware_signed_step;
    /* BCryptGenRandom()'s NTSTATUS. The seed is cryptographic by contract, so
     * a failure here is a refusal, never a weaker fallback. */
    int32_t firmware_seed_status;
    /* The NVRAM file as staged, and the stripped/padded/tokened image that
     * was actually pushed. brcmf_fw_nvram_strip() (firmware.c:395-448) turns
     * "<var>=<value>\n" text into NUL-separated records; before v5 this
     * driver pushed the raw text, so a large difference between these two is
     * expected and correct. */
    uint32_t nvram_source_length;
    uint32_t nvram_stripped_length;
    /* enum apple_bcm_wifi_nvram_detail. */
    uint32_t nvram_detail;
    /* The firmware blob length the memory map advertises as fw.end - fw.start,
     * i.e. what the signature is expected to cover. */
    uint32_t firmware_image_length;
    /* The trailer: its lowest TCM address (upstream's final `address`) and its
     * total length up to the top of RAM. Together with the per-record
     * addresses below this is enough to re-derive the whole layout offline
     * from a TCM dump. */
    uint32_t firmware_trailer_address;
    uint32_t firmware_trailer_length;
    uint32_t firmware_seed_address;
    uint32_t firmware_signature_address;
    uint32_t firmware_signature_length;
    uint32_t firmware_vstatus_address;
    uint32_t firmware_memmap_address;
    /* The bootloader heap window every rTLV was bounds-checked against
     * (pcie.c:1920-1922). A trailer address below heap_end is the refusal
     * APPLE_BCM_WIFI_SIGNED_STEP_HEAP_OVERLAP reports. */
    uint32_t firmware_heap_start;
    uint32_t firmware_heap_end;
    /* The image's first little-endian word. On the signed path it is recorded
     * but deliberately NOT written to TCM offset 0 (pcie.c:2015 and
     * :2252-2259), so a non-zero value here with firmware_boot_path == 3 is
     * correct, not a missed write. */
    uint32_t firmware_reset_vector;
    /* The ramsize-4 word as the host left it (the NVRAM length token) and as
     * the poll last saw it. Equal means the firmware never wrote anything --
     * which is what 0xC0000185 means and is worth having explicitly, because
     * "unchanged" and "changed to something implausible" are different bugs. */
    uint32_t firmware_shared_word_written;
    uint32_t firmware_shared_word_last;
    /* How long the poll actually waited, in milliseconds. */
    uint32_t firmware_wait_ms;
    /*
     * THE SINGLE MOST INFORMATIVE FIELD IN THIS BLOCK. The 0x28-byte
     * verification area (BRCMF_VSTATUS_SIZE, pcie.c:1914) that the host
     * placed zeroed into the trailer, read straight back out of TCM after the
     * CA7 was released. The host wrote zeros; anything non-zero here was
     * written by the signed bootloader and is its verdict on the image. All
     * zero means the bootloader never got as far as recording one.
     */
    uint32_t firmware_vstatus[10];
    /*
     * The Wi-Fi OTP read, which before v5 was never even attempted on this
     * part (the plan table had no 0x4388 entry, so wifi_module/wifi_vendor/
     * wifi_version came back empty and the manifest-vs-OTP cross-check in
     * AppleBcmWifiLoadManifest() silently did not run). otp_detail is an
     * enum apple_bcm_wifi_backplane_detail describing the attempt, and the
     * first four words of the OTP region are recorded raw so a parse failure
     * can be told apart from a region that is not answering at all.
     */
    uint32_t otp_detail;
    uint32_t otp_first_words[4];
    /* Was version 5's explicit tail padding. Version 6 appends past it, so it
     * is now interior; it keeps its offset and its name because a v5 record on
     * disk still has it there. */
    uint32_t reserved4;

    /*
     * ---- Everything from here down was APPENDED in version 6 (2026-08-01).
     * Every field above keeps the offset it had in versions 1-5, and the first
     * field here sits at exactly 440 -- version 5's whole size. ----
     *
     * WHY. v5 did its job: it proved the signed path ran end to end -- trailer
     * built, signature placed, TCM cleared, CA7 released per the signed
     * footer, none of which had ever executed on this hardware. Then the
     * completion poll took a SYNCHRONOUS EXTERNAL ABORT reading the
     * top-of-RAM word (ESR 0x92000010, DFSC 0x10, FAR = Bar2 + 0x4dfffc), and
     * guarded EL2 probes showed BAR0 and BAR2 both dead: the whole endpoint
     * had left the bus.
     *
     * v5 could not tell that apart from "the firmware came up and published
     * nothing" -- both were firmware_status 0xC0000185. These fields exist so
     * the next record answers, from config space alone, whether the DEVICE
     * was still there, and if not, what the last thing it said was.
     */
    /* enum apple_bcm_wifi_device_liveness. The last verdict the poll
     * computed, and the one it acted on. */
    uint32_t firmware_liveness;
    /* The verdict at the moment the poll gave up. Equal to firmware_liveness
     * unless the device came and went. */
    uint32_t firmware_liveness_at_failure;
    /* PCI Express Link Status. Bit 13 is Data Link Layer Link Active; the low
     * bits are the negotiated speed and width, so a link that came back
     * DEGRADED is visible here rather than only "up". Zero means the PCI
     * Express capability could not be read, in which case the link took no
     * part in the verdict. */
    uint32_t firmware_link_status;
    /* Config 0x00 and 0x04 exactly as read, so the verdict above can be
     * re-derived offline instead of trusted. 0xffffffff at 0x00 is the root
     * complex completing an Unsupported Request: the function is gone. */
    uint32_t firmware_config_vendor_device;
    uint32_t firmware_config_command_status;
    /* Config 0x18 -- BAR2's base. A function-level reset reverts it to zero
     * while leaving the OS's mapping pointing at an address nothing decodes,
     * which is the failure this catches before a BAR read finds it the hard
     * way. */
    uint32_t firmware_config_bar2_base;
    /* ChipCommon's chipid read back through the FIXED BAR0 aperture after the
     * release -- the middle rung of the poll's ladder. 0x10044388 means the
     * backplane was answering; 0xffffffff means it was not (or the probe was
     * skipped because config space had already said no). */
    uint32_t firmware_backplane_probe;
    /* How long the driver waited after the CA7 release before touching any
     * BAR at all, and how many poll iterations ran. brcmfmac has no settle;
     * see APPLE_BCM_WIFI_FW_SETTLE_MS for why this one does. */
    uint32_t firmware_settle_ms;
    uint32_t firmware_poll_iterations;
    /* Was version 6's explicit tail padding. Version 7 appends past it, so it
     * keeps its offset and its name: 0.14.0.0 shipped v6 to hardware, so
     * records with reserved5 at 476 exist. */
    uint32_t reserved5;

    /*
     * ---- APPENDED in version 7 (2026-08-01), at exactly 480. ----
     *
     * WHY. v6 asked "is the device still on the bus?" and got "yes" -- and
     * the abort happened anyway, because the device being alive and the
     * address being backed are different propositions. The endpoint was
     * decoding, bus-mastering, holding its BAR, and target-aborting reads of
     * the top of its own SRAM. So TCM is no longer read after the release
     * without positive evidence from a register block that still answers.
     */
    /* MAILBOXINT read through the FIXED BAR0 PCIe2 aperture after the
     * release, and whether it ever indicated anything. TCM is not read until
     * it does -- see APPLE_BCM_WIFI_SIGNED_STEP_NO_COMPLETION_SIGNAL. */
    uint32_t firmware_mailbox_probe;
    uint32_t firmware_mailbox_signalled;
    /* Explicit again, for the same reason reserved1..5 were: with these the
     * struct is 496 bytes, a multiple of its 8-byte alignment. */
    uint32_t reserved6;
    uint32_t reserved7;

    /*
     * ---- APPENDED in version 8 (2026-08-01), at exactly 496. ----
     *
     * WHY. The ladder came back with no boundary at all: the ENTIRE BAR2
     * aperture target-aborts after the signed release -- offset 0 as dead as
     * the top word -- and it never returns for the rest of the boot, while
     * BAR0 keeps answering a real chipid and MAILBOXINT stays 0. A whole
     * aperture dying at once is a lost WINDOW, not unmapped memory, and BAR2
     * on these parts is steered by the Broadcom vendor register at config
     * 0x84 (hci_bcm4377.c bcm4377_init_cfg).
     *
     * So: the windows are snapshotted while the device is provably healthy
     * and compared afterwards, and the backplane state that IS still readable
     * is captured -- because vstatus, the thing that would say why, lives in
     * the aperture that closed.
     */
    /* Config 0x84 (BAR2_WINDOW) and 0x80 (BAR0_WINDOW1) immediately before
     * the CA7 release and again after it. A difference between before and
     * after IS the diagnosis. Equal values falsify the window hypothesis --
     * which is worth as much, and is why both are recorded. */
    uint32_t firmware_bar2_window_before;
    uint32_t firmware_bar2_window_after;
    uint32_t firmware_bar0_window1_before;
    uint32_t firmware_bar0_window1_after;
    /* Non-zero if the driver had to put a window back. */
    uint32_t firmware_vendor_windows_restored;
    /*
     * THE QUESTION VSTATUS CANNOT ANSWER, because vstatus is inside the
     * aperture that closed. Read through BAR0, which stays alive.
     *
     * RESET_CTL bit 0 SET  -> the CA7 is in reset: the ROM rejected the image
     *                         or never started it.
     * RESET_CTL bit 0 CLEAR and IOCTL CPUHALT clear -> it is executing, and
     *                         the silence is the firmware's own.
     *
     * NOT CAPTURED as of 0.21.0.0, and 0xffffffff is the "not attempted"
     * sentinel. The ARM wrapper is reachable ONLY through the dynamic BAR0
     * window, which is measured dead in exactly the state these fields would
     * be read in -- reading it bugchecked 0.20.0.0 (ESR 0x92000010,
     * FAR 0x5c20f0408). There is no fixed aperture for the CA7 and no way to
     * probe a read without risking the abort, so the measurement is dropped
     * rather than the boot. If it is ever needed, it has to be taken while
     * the device is provably healthy -- BEFORE the release, not after.
     */
    uint32_t firmware_arm_ioctl_post;
    uint32_t firmware_arm_reset_ctl_post;
    /* ChipCommon's watchdog counter -- non-zero means something armed it, and
     * a watchdog expiry is one way the aperture could have gone. */
    /* Eight uint32_t bring the struct to exactly 528 bytes, a multiple of its
     * 8-byte alignment, so no explicit tail padding is needed this time. */
    uint32_t firmware_chipcommon_watchdog;

    /*
     * ---- APPENDED in version 9 (2026-08-01), at exactly 528. ----
     *
     * WHY. The window hypothesis was confirmed, and the number was not
     * "changed by the release" -- it was ZERO. fn0's BAR2_WINDOW has
     * apparently never been programmed by anything, so the TCM aperture
     * decodes nothing and 2.2 MB of POSTED writes went nowhere while
     * reporting success. Only reads ever complained.
     *
     * These fields make that state visible from any record, and pin the
     * read-back that should have caught it on day one.
     */
    /* The whole Broadcom vendor window set, as read at snapshot time.
     * MEASURED on fn0: 0x70=18101000, 0x74=0, 0x78=0, 0x88=00080380 --
     * an incompletely programmed set, unlike fn1's. */
    uint32_t firmware_cfg_bar0_window2;
    uint32_t firmware_cfg_core2_window1;
    uint32_t firmware_cfg_core2_window2;
    uint32_t firmware_cfg_subsystem_control;
    /* config 0x84 as read immediately BEFORE the image copy. Zero here means
     * the download was refused (SIGNED_STEP_BAR2_WINDOW_UNSET) rather than
     * swallowed. Compare against firmware_bar2_window_before, which is
     * sampled later, just before the CA7 release: if this is non-zero and
     * that one is zero, the release zeroed it; if BOTH are zero it was never
     * programmed at all. That distinction changes the fix completely. */
    uint32_t firmware_bar2_window_at_download;
    /* The first and last words of the image read straight back out of TCM
     * after the copy, and whether they matched. A window that is present but
     * too SHORT loses the tail while the head lands, so both are checked. */
    uint32_t firmware_image_readback_first;
    uint32_t firmware_image_readback_last;
    uint32_t firmware_image_readback_ok;
    /* PCI Status after two posted probe writes at RamBase and at the last
     * word of the RAM window, and whether it came back clean. This is the
     * aperture test that risks nothing: writes cannot fault, and the verdict
     * is read from config space. Bit 11 (Signaled Target Abort) set here means
     * the endpoint refused the writes -- the aperture does not reach the RAM
     * window, and the download must not proceed. */
    uint32_t firmware_aperture_probe_status;
    uint32_t firmware_aperture_probe_ok;
    /* PCIe2 indirect config register 0x4e0 (REG_BAR2_CONFIG), read before and
     * after the write-back that re-arms the TCM aperture's sizing logic --
     * brcmf_pcie_attach()'s "BAR1 window may not be sized properly"
     * (pcie.c:812-824), which this driver never performed. If the aperture
     * probe passes on a boot where these are non-zero, this was the fix. */
    uint32_t firmware_bar2_config_before;
    uint32_t firmware_bar2_config_after;

    /*
     * ---- APPENDED in version 12 (2026-08-01), at exactly 576. ----
     *
     * WHY. The sizing quirk was convicted by a three-boot A/B with HwIdentify
     * unchanged throughout: without it, identify succeeds and the OTP reads;
     * with it, the NEXT device start takes an external abort reading the
     * windowed BAR0 page. It is now default-OFF behind a registry value so
     * the operator can bisect it in one boot each with no rebuild.
     */
    /* The Parameters value TcmApertureSizingQuirk as read this start
     * (0 = default, off). */
    uint32_t firmware_sizing_quirk_enabled;
    /* 1 if the quirk actually executed during THIS start. */
    uint32_t firmware_sizing_quirk_ran;
    /* TcmApertureSizingQuirkRan as found at the START of this start, i.e.
     * whether the quirk ran during some PREVIOUS one. This is the
     * cross-restart attribution: the quirk's damage never appears in the pass
     * that runs it -- identify has already succeeded by then -- it appears
     * when PnP retries. A record with prior_run = 1 and a failed identify is
     * the quirk, not a new bug. */
    /* Version 12 ended here with a reserved9 pad at 588 and a total of 592. */
    uint32_t firmware_sizing_quirk_prior_run;
    /*
     * The Parameters value TcmAperturePostedProbe as read this start
     * (0 = default, off). Appended in version 13 -- see the header note.
     *
     * WHY IT EXISTS. The posted-write aperture probe is the only thing
     * present in 0.20.0.0, 0.21.0.0 and 0.22.0.0 -- all of which abort in the
     * NEXT start's HwIdentify at the sys_mem wrapper -- and absent from
     * 0.19.0.0, which identifies cleanly. The sizing quirk was ruled out by
     * 0.22.0.0, which had it OFF and failed identically. "Posted writes
     * cannot fault" is true of the writer and says nothing about a target
     * that latches Signaled Target Abort and then stops decoding its own
     * windowed BAR0 page.
     *
     * With this and firmware_sizing_quirk_enabled both zero, the driver
     * reproduces 0.19.0.0 exactly: it refuses on 0x84 == 0 having touched
     * BAR2 not at all.
     */
    uint32_t firmware_aperture_probe_enabled;
    /*
     * RESTORING THE SIZE-TO-VERSION BIJECTION, 2026-08-01.
     *
     * v13 originally spent v12's tail pad on firmware_aperture_probe_enabled,
     * which left the record 592 bytes in BOTH versions. That broke
     * the telemetry layout contract --check outright -- known_sizes
     * maps 592 to 12, the header said 13, and the generator aborts on the
     * Wi-Fi record before it ever reaches Bluetooth's or ANS's, so it blocked
     * every other driver's layout regeneration too.
     *
     * "Teach the decoder to key on version instead" was the alternative and
     * is the wrong trade: that tool exists BECAUSE a size-based gate silently
     * mis-decoded an appended field once already, and the size-to-version map
     * is its invariant, not an implementation detail. Two words of padding
     * are cheaper than an exception to it.
     *
     * So the record grows to 600 and every version keeps a unique size.
     */
    uint32_t reserved9;
    uint32_t reserved10;

    /*
     * ---- APPENDED in version 14 (2026-08-01), at exactly 600. ----
     *
     * THE BAR2 QUESTION, SETTLED IN ONE BOOT.
     *
     * Every field below is filled BEFORE any BAR2 transaction is attempted,
     * from values the driver already holds, and none of them costs a bus
     * access that could fault. Together they answer the four things that were
     * still being inferred across boots:
     *
     *   1. WHAT DID WINDOWS ACTUALLY GRANT?      tcm_granted_length
     *      The translated resource list's BAR2 length, not a constant, not a
     *      config-space BAR read. Also present at offset 457 as bar2_length;
     *      recorded again here because the decision below was taken against
     *      THIS copy, and a decoder should not have to assume they agree.
     *
     *   2. WHAT DOES CONFIG 0x84 READ?           tcm_cfg_bar2_window
     *      Sampled at the decision point on fn0. Measured 0 on this unit,
     *      and 0x19000000 on the working fn1 -- whose BAR2 shows the SAME
     *      2 MB cliff, which is why that value is not copied across.
     *
     *   3. WHAT WINDOW DID THE DRIVER COMPUTE?   tcm_window_base,
     *                                            tcm_window_length
     *      Base is m1n1's observed SRAM_BASE; length is derived from the
     *      sys_mem core's own bank registers. Compare tcm_window_base +
     *      tcm_window_length against tcm_granted_length: if the window fits
     *      and the aperture still dies, the granted length was never the
     *      constraint and the cliff is inside the endpoint.
     *
     *   4. WHERE WOULD IT HAVE WRITTEN FIRST?    tcm_first_write_offset,
     *                                            tcm_first_write_address
     *      The BAR2 offset and the full physical address of the first store
     *      the firmware download would have issued. tcm_first_write_performed
     *      says whether it was ISSUED -- it is 0 whenever the driver refused,
     *      which is the shipped default. The address is recorded either way:
     *      that is the entire point, since the value is what an EL2 probe or
     *      a macOS-side read needs, and obtaining it must not cost a boot.
     */
    /* The BAR2 length the PnP arbiter granted, as the decision used it. */
    uint32_t tcm_granted_length;
    /* Config 0x84 (BAR2_WINDOW) on THIS function, read at the decision
     * point. 0xffffffff means config space did not answer. */
    uint32_t tcm_cfg_bar2_window;
    /* The TCM window the driver computed: RamBase, and the size derived from
     * the memory core (after any image ramsize override). */
    uint32_t tcm_window_base;
    uint32_t tcm_window_length;
    /* The BAR2 offset of the first store the download would issue, and
     * whether that offset plus one word fits inside tcm_granted_length. Zero
     * in the second field means the window itself runs off the end of the
     * aperture the OS granted -- an arithmetic refusal, no bus access. */
    uint32_t tcm_first_write_offset;
    uint32_t tcm_first_write_within_grant;
    /* bar2_physical_address + tcm_first_write_offset, i.e. the address a
     * bus-level probe should be pointed at. Recorded whether or not the write
     * was performed. */
    uint64_t tcm_first_write_address;
    /* 1 only if a store to tcm_first_write_offset was actually ISSUED this
     * start. 0 is the shipped default and is a success, not a failure. */
    uint32_t tcm_first_write_performed;
    /* 1 once a non-faulting proof exists that the endpoint decodes the RAM
     * window. Only the posted-write probe can set it. */
    uint32_t tcm_decode_proven;
    /* enum apple_bcm_wifi_tcm_gate -- which gate the decision stopped at. */
    uint32_t tcm_gate;
    /*
     * The FIRST TCM access the choke point refused this start, as
     * enum apple_bcm_wifi_tcm_verdict plus the offset and length asked for,
     * and how many refusals happened in total. A refusal is the driver
     * working; these fields exist so "which call site wanted what" does not
     * need a kernel debugger. tcm_refusal_verdict is 0xffffffff when the
     * refusal came from the decode gate rather than from the planner.
     */
    uint32_t tcm_refusal_verdict;
    uint32_t tcm_refusal_offset;
    uint32_t tcm_refusal_length;
    uint32_t tcm_refusal_count;
    /* Explicit tail padding, for the same reason reserved1..10 exist: with it
     * the record is 664 bytes, a multiple of its 8-byte alignment, so no
     * IMPLICIT padding is left for a decoder to guess at. */
    uint32_t reserved11;

    /*
     * ---- APPENDED in version 15 (2026-08-01), at exactly 664. ----
     *
     * EVERYTHING THAT DETERMINES WHAT BAR2 DECODES, READ THE ONLY WAY THAT
     * CANNOT WEDGE THE MACHINE.
     *
     * WHY THIS BLOCK EXISTS. v14 answered its question in one boot and the
     * answer eliminated the leading theory: granted length 0x1000000, window
     * [0x200000,0x4e0000), so the window ends 11 MB short of the end of the
     * grant. THE ARBITER WAS NEVER THE CONSTRAINT. The cliff is inside the
     * endpoint, and the registers that place it are all in config space.
     *
     * The same night refuted the technique that was supposed to test the
     * aperture: with the posted-write probe enabled the machine HUNG rather
     * than aborted -- no fault code, no bugcheck, no evidence, power cycle.
     * So the safety property was restated from "cannot fault" to CANNOT FAIL
     * TO COMPLETE, and only root-complex-terminated transactions have it.
     * Every field below comes from one of those: PCI config space, or the
     * fixed BAR0 aperture. Not one of them costs a BAR2 transaction.
     */
    /*
     * The Broadcom vendor window set as read AT THE APERTURE DECISION -- not
     * at the pre-release snapshot, which no longer happens because the driver
     * refuses long before the CA7 release. The v9 firmware_cfg_* fields have
     * the same names and are now always zero; these are the live ones.
     *
     * MEASURED on fn0: 0x70 = 0x18101000, 0x74 = 0, 0x78 = 0, 0x80 =
     * 0x18123000, 0x84 = 0, 0x88 = 0x00080380 -- an incompletely programmed
     * set. fn1, which works, has all of them written by bcm4377_init_cfg().
     */
    uint32_t tcm_cfg_bar0_window1;
    uint32_t tcm_cfg_bar0_window2;
    uint32_t tcm_cfg_core2_window1;
    uint32_t tcm_cfg_core2_window2;
    uint32_t tcm_cfg_subsystem_control;
    /*
     * REG_BAR2_CONFIG (0x4E0) read DIRECTLY from extended config space, as a
     * second opinion on the same register the PCIe2 indirect path reports in
     * firmware_bar2_config_before. Compare them:
     *
     *   agree      -> the value is trustworthy, and it is the endpoint's own
     *                 statement about BAR2's size/enable
     *   disagree   -> one of the two paths is lying, which is the finding
     *   _ok == 0   -> the platform did not serve extended config at all, so
     *                 only the BAR0 indirect value exists. NOT a failure of
     *                 the device.
     */
    uint32_t tcm_bar2_config_ext;
    uint32_t tcm_bar2_config_ext_ok;
    /*
     * APPLE_BCM_WIFI_FN1_BAR2_WINDOW_REFERENCE -- what the WORKING Bluetooth
     * function programs into its own 0x84. Recorded as a constant so the
     * record is self-contained: one glance shows fn0's 0x84 against the value
     * a function that successfully reads BAR2+0x400454 uses. See the block
     * comment on the define for why it is reference and not remedy.
     */
    uint32_t tcm_fn1_reference_window;
    /*
     * 1 in every record this build produces. It says, on the wire, that the
     * posted-write probe is GONE rather than merely off -- so a record showing
     * firmware_aperture_probe_enabled = 1 alongside this means the operator's
     * knob was seen and ignored, not that a probe ran.
     */
    uint32_t tcm_probe_refuted;
    /* Explicit tail padding: with it the record is 704 bytes, a multiple of
     * its 8-byte alignment, and 704 is unique among the shipped sizes. */
    uint32_t reserved12;

    /*
     * ---- APPENDED in version 16 (2026-08-01), at exactly 704. ----
     *
     * THE TEARDOWN BREADCRUMB.
     *
     * WHY. 0.24.0.0's start path did exactly what it was designed to do --
     * refused, returned 0xC00000A3, stayed diagnosable -- and then the
     * machine took an IRQL_NOT_LESS_OR_EQUAL (0xA) reading a stale pointer at
     * DISPATCH_LEVEL with the devnode already Removed. Every field the start
     * path needed was in the record; the unwind had none at all, so the stage
     * had to be inferred from a faulting address. It does not any more.
     *
     * teardown_stage is published at EVERY unwind step, so a stop mid-
     * teardown leaves the last COMPLETED step behind. Read it first: if it is
     * RELEASE_COMPLETE the unwind finished and the fault is downstream of
     * this driver; anything less names the step in progress.
     */
    /* enum apple_bcm_wifi_teardown_stage. */
    uint32_t teardown_stage;
    /* APPLE_BCM_WIFI_TEARDOWN_HELD_* -- what was still held when
     * EvtDeviceReleaseHardware was ENTERED. Zero on a clean refuse-and-unwind
     * (PrepareHardware released everything itself); non-zero means the two
     * unwind paths disagree about ownership. */
    uint32_t teardown_flags;
    /*
     * How many times each callback ran against THIS device object. PnP can
     * retry PrepareHardware without re-running AddDevice, and a count above 1
     * says so -- which changes what "the previous start" even means.
     *
     * These reset when the devnode is removed and re-added, because the
     * context is zeroed then. start_generation below is the one that does
     * not.
     */
    uint32_t prepare_hardware_count;
    uint32_t prepare_hardware_failures;
    uint32_t release_hardware_count;
    /*
     * How many times the telemetry publish REFUSED because it was called
     * above PASSIVE_LEVEL. Registry writes require PASSIVE, and a publish
     * from a DPC would itself be an IRQL_NOT_LESS_OR_EQUAL -- the exact
     * bugcheck this block was added for. Every call site is PASSIVE today;
     * this counts the day one is not, instead of crashing to prove it.
     * Non-zero here is a driver bug, and a benign one, which is the point.
     */
    uint32_t publish_irql_refusals;
    /*
     * A monotonic count of start attempts that SURVIVES device removal,
     * kept in the service Parameters key rather than in the context.
     *
     * On this bench a devnode restart is the fastest way to exercise the
     * driver, so the remove path runs far more often than it would on a
     * normal boot. Without this, every record looks like the first start and
     * a fault that only appears on the fifth cycle is invisible.
     */
    uint32_t start_generation;
    uint32_t reserved13;

    /*
     * ---- APPENDED in version 17 (2026-08-02), at exactly 736. ----
     *
     * TWO BLOCKS, ANSWERING TWO DIFFERENT QUESTIONS. Read them in this order.
     *
     * ==================================================================
     * BLOCK ONE: IS THE BAR2 APERTURE INTERNALLY SIZED TO 2 MB?
     * ==================================================================
     *
     * THE OBSERVATION THAT REFRAMES NINE BOOTS. Every note in this driver
     * describes the measured cliff as "it dies at 0x200000, which is EXACTLY
     * RamBase", and treats that coincidence as the finding. 0x200000 is also
     * EXACTLY 2 MB -- a natural power-of-two aperture size -- and a 2 MB cliff
     * inside a BAR that sizes as 16 MB is the signature of a SIZE FIELD, not
     * of a memory boundary. For BCM4388 those two numbers happen to be the
     * same number for entirely unrelated reasons, and the driver has been
     * reading the coincidence in the less useful direction the whole time.
     *
     * AND UPSTREAM NAMES THE MECHANISM IN SO MANY WORDS. brcmf_pcie_attach()
     * (pcie.c:715-724) is four lines long and its comment is the diagnosis:
     *
     *     / * BAR1 window may not be sized properly * /
     *     brcmf_pcie_select_core(devinfo, BCMA_CORE_PCIE2);
     *     brcmf_pcie_write_reg32(devinfo, ..CONFIGADDR, 0x4e0);
     *     config = brcmf_pcie_read_reg32(devinfo, ..CONFIGDATA);
     *     brcmf_pcie_write_reg32(devinfo, ..CONFIGDATA, config);
     *
     * It is called from brcmf_pcie_setup() (pcie.c:2154) -- AFTER
     * brcmf_chip_attach() has done the watchdog reset, and BEFORE
     * brcmf_chip_get_raminfo() and before the first TCM byte. Unconditional,
     * every part, every probe. This driver has never run it on a boot where it
     * could have helped.
     *
     * AND CONFIG 0x84 IS A RED HERRING FOR fn0, WHICH IS WORTH STATING
     * PLAINLY BECAUSE SO MUCH OF THIS FILE ARGUES ABOUT IT. brcmfmac runs
     * BCM4387 with rambase 0x740000 -- SEVEN AND A QUARTER MEGABYTES into the
     * same BAR1 -- and never writes config 0x84 anywhere in pcie.c. If the
     * power-on default of 0x84 limited this family's aperture to 2 MB, that
     * driver could not work on any part in it. Whatever 0x84 does for the
     * Bluetooth function, it is not what is capping fn0.
     *
     * SO THE BLOCK BELOW READS THE WHOLE FIVE-DWORD-PER-BAR DESCRIPTOR rather
     * than the single dword at 0x4E0, both ways, and records what the re-arm
     * changed. Eight config reads, twice, root-complex terminated, incapable
     * of aborting and incapable of failing to complete.
     *
     * ==================================================================
     * BLOCK TWO: THE BAR0 BACKPLANE ROUTE.
     * ==================================================================
     *
     * The design is on enum apple_bcm_wifi_tcm_backend in AppleBcmWifiCore.h
     * and the operator interface is on APPLE_BCM_WIFI_REG_BACKPLANE_ROUTE in
     * AppleBcmWifiHardware.h. What matters for a decoder is that every field
     * here is filled whether or not the route is enabled: with the knob off
     * the driver still plans both probe addresses and publishes them, so the
     * boot that arms the probe is never the boot that discovers the plan was
     * malformed.
     */

    /*
     * REG_BAR2_CONFIG and its neighbours, 0x4E0..0x4FC, read through the
     * PCIe2 core's CONFIGADDR/CONFIGDATA indirection at the FIXED BAR0+0x2000
     * aperture. Index 0 is 0x4E0 (BRCMF_PCIE_CFGREG_REG_BAR2_CONFIG) and index
     * 5 is 0x4F4 (BRCMF_PCIE_CFGREG_REG_BAR3_CONFIG), so indices 1..4 are the
     * rest of BAR2's descriptor and 6..7 are the start of BAR3's -- which
     * makes BAR3 a free control: a size field should read DIFFERENTLY there.
     */
    uint32_t bar_config_indirect[8];
    /* The same eight registers read straight out of EXTENDED config space.
     * Compare against bar_config_indirect index for index. */
    uint32_t bar_config_ext[8];
    /* Bit N is set when bar_config_ext[N] came from a config read that
     * SUCCEEDED. A zero bit means the platform did not serve that extended
     * dword, which is a fact about the root complex and not about the
     * device. */
    uint32_t bar_config_ext_ok;
    /* 1 only when every dword whose _ok bit is set matched its indirect
     * counterpart. Zero with a full _ok mask means one of the two paths is
     * lying, and that is itself the finding. */
    uint32_t bar_config_paths_agree;

    /* BAR2's own base register (config 0x18/0x1c) as the ENDPOINT holds it,
     * next to the length the arbiter granted in tcm_granted_length. A zero or
     * all-ones low half means Windows' assignment is gone, which would make
     * every other BAR2 conclusion meaningless. */
    uint32_t cfg_bar2_base_lo;
    uint32_t cfg_bar2_base_hi;
    /* Config 0x04 (Command in the low half, Status in the high half) at the
     * aperture decision and again after the sizing re-arm. Status bit 27
     * (Signaled Target Abort) and bit 29 (Received Target Abort) are the
     * endpoint's own record of an access it refused; Command bit 1 is memory
     * decode, without which nothing about BAR2 means anything. */
    uint32_t cfg_command_status_at_plan;
    uint32_t cfg_command_status_after_quirk;

    /* What this build ships as the sizing quirk's default, recorded so a
     * record is self-describing rather than requiring the reader to know
     * which driver version wrote it. */
    uint32_t sizing_quirk_default;
    /*
     * 1 when the quirk was SKIPPED because the previous start ran it and never
     * survived to a subsequent chip identification.
     *
     * THE INTERLOCK, AND WHY IT IS SHAPED THIS WAY. The quirk's damage, if it
     * has any, lands one start LATE -- in the next HwIdentify, at the sys_mem
     * wrapper. A knob alone cannot protect against that, because the boot that
     * would clear the knob is the boot that cannot run. So the breadcrumb
     * TcmApertureSizingQuirkRan is written BEFORE the quirk and cleared only
     * once a LATER start has identified the chip successfully. Finding it
     * still set at the next quirk decision therefore means "the last start
     * that ran this never got far enough to prove the chip survived" -- and
     * the quirk self-disables. Worst case is one damaged start, never two.
     */
    uint32_t sizing_quirk_self_disabled;
    /* 1 when this start found the breadcrumb set AND identified the chip, so
     * the previous quirk-running start is retroactively exonerated. */
    uint32_t sizing_quirk_survived_previous;
    /* 0x4E0 re-read from EXTENDED config after the write-back, to sit beside
     * firmware_bar2_config_after (the indirect path's copy). */
    uint32_t bar2_config_ext_after;
    /* 1 when the re-arm changed the value on either path. A ZERO here with the
     * quirk enabled is the strongest single refutation of the "aperture is
     * mis-sized" hypothesis available without another boot. */
    uint32_t bar2_config_changed;

    /* enum apple_bcm_wifi_tcm_backend -- which route TCM accesses would take
     * this start. 0 (NONE) is the shipped default and is a success. */
    uint32_t tcm_backend;
    /* The TcmBackplaneRoute Parameter as read this start. */
    uint32_t tcm_backplane_enabled;
    /* The TcmBackplaneBase Parameter as read this start (default 0). */
    uint32_t tcm_backplane_base;
    /* The two backplane addresses the round trip would touch: RamBase, and the
     * top-of-RAM word at RamBase + RamSize - 4. Recorded whether or not
     * anything is issued -- that is the point. */
    uint32_t tcm_backplane_low_address;
    uint32_t tcm_backplane_high_address;
    /* enum apple_bcm_wifi_tcm_verdict from AppleBcmWifiPlanTcmBackplaneAccess()
     * for the high address (the stricter of the two). Non-zero means the plan
     * itself was refused and no probe was possible. */
    uint32_t tcm_backplane_plan_verdict;
    /* enum apple_bcm_wifi_backplane_probe_stage. The LAST COMPLETED step. If
     * a boot dies here, the killing access is the next one. */
    uint32_t tcm_backplane_probe_stage;
    /* The round trip, word for word. saved is the pre-probe contents;
     * readback1 and readback2 are what came back after each pattern. */
    uint32_t tcm_backplane_low_saved;
    uint32_t tcm_backplane_low_readback1;
    uint32_t tcm_backplane_low_readback2;
    uint32_t tcm_backplane_high_saved;
    uint32_t tcm_backplane_high_readback1;
    uint32_t tcm_backplane_high_readback2;
    /* The NTSTATUS the probe returned, as an unsigned word. */
    uint32_t tcm_backplane_probe_status;
    /* How many 4 KiB window moves and how many bytes the download issued
     * through this route. Both zero on every refusal, which is the shipped
     * default; non-zero here is the first record in this project's history in
     * which firmware bytes reached the chip. */
    uint32_t tcm_backplane_window_moves;
    uint32_t tcm_backplane_bytes_written;
    /* Explicit tail padding: with it the record is 912 bytes, a multiple of
     * its 8-byte alignment and unique among every shipped size. */
    uint32_t reserved14;

    /*
     * ==================================================================
     * VERSION 18 -- THE ENDPOINT'S OWN ANSWER, AT ZERO BUS COST.
     * ==================================================================
     *
     * Everything above this line about WHERE the firmware RAM lives is
     * inference from other people's source: brcmfmac's rambase table, m1n1's
     * hand-copied version of it, and the Bluetooth function's arithmetic.
     * None of it is a measurement of THIS die.
     *
     * The die has been telling us the whole time. The EROM this driver reads
     * successfully on every start enumerates each core's address regions, and
     * brcmf_chip_dmp_get_regaddr() -- which this driver copied line for line
     * -- throws away every region that is not a 4 KiB or 8 KiB register
     * block (chip.c:870-872), which is precisely the shape a multi-megabyte
     * RAM aperture has. The information was fetched and discarded on every
     * one of the last fifteen boots.
     *
     * These fields are filled by PARSING A BUFFER THAT IS ALREADY IN HOST
     * MEMORY. No window is moved, no register is read, nothing is written.
     * They are therefore present on EVERY start including the default
     * all-knobs-off refusal, which is the point: the next boot answers the
     * backplane-base question whether or not anybody arms anything.
     */

    /* How many address descriptors the walk saw, and whether the table held
     * more than the capture array. */
    uint32_t erom_region_count;
    uint32_t erom_regions_truncated;

    /*
     * THE DECIDING FIELD. 1 when some SLAVE region in the EROM wholly
     * contains [RamBase, RamBase+RamSize) at the backplane base the route is
     * configured for -- i.e. when the chip itself agrees that TCM offset
     * RamBase is backplane TcmBackplaneBase+RamBase.
     *
     *   1 => the backplane route is targeting real, enumerated memory and
     *        TcmBackplaneRoute may be armed.
     *   0 => it is not, and arming the route would be a guess. Read
     *        erom_largest_slave_base instead: that is where the RAM actually
     *        is, and TcmBackplaneBase can be set to reach it without a
     *        rebuild.
     */
    uint32_t erom_ram_region_found;
    uint32_t erom_ram_region_base;
    uint32_t erom_ram_region_size;
    uint32_t erom_ram_region_core;

    /* The largest non-register SLAVE region in the whole table, whichever
     * core owns it. When erom_ram_region_found is 0 this is the answer to
     * "then where is it", and when it is 1 the two should agree. */
    uint32_t erom_largest_slave_found;
    uint32_t erom_largest_slave_base;
    uint32_t erom_largest_slave_size;
    uint32_t erom_largest_slave_core;

    /*
     * Every address descriptor belonging to the sys_mem core (0x849), RAW,
     * as {address descriptor, size descriptor} pairs in EROM order: index
     * 2*k is the k'th region's address descriptor and 2*k+1 is its size
     * descriptor (0 when the region did not carry one). A FLAT array rather
     * than [8][2] because the diag layout generator models one dimension and
     * refuses what it cannot model -- and a decoder that silently guesses at
     * a two-dimensional layout is exactly the failure this project pins
     * offsets to prevent.
     *
     * Raw words rather than decoded ones because this driver has already
     * spent two boots on a sys_mem field-layout mistake, and a raw dword
     * survives a wrong decode. The register block at 0x18024000 will be one
     * of these pairs; anything else is new information.
     */
    uint32_t erom_sysmem_region_count;
    uint32_t erom_sysmem_regions[16];

    /*
     * ==================================================================
     * THE PRE-WRITE READ SWEEP.
     * ==================================================================
     *
     * 0.27.0.0's six-access round trip proves two WORDS -- RamBase and the
     * top-of-RAM word -- and then, if armed, the download writes 2 270 871
     * bytes across 736 pages that nothing has ever touched. Every one of
     * those is a WRITE, and on this fabric a write to an address that does
     * not answer does not abort, it WEDGES (measured 2026-08-01, BAR2,
     * StartPending until a power cycle). Two proven words do not license 736
     * unproven pages.
     *
     * So before the backend is switched, one 32-bit READ is issued at the
     * start of every window granule across the RAM window. A read is the
     * survivable direction: it either completes, or it arrives as a
     * synchronous external abort with a faulting address, on a boot whose
     * record was flushed a moment earlier. The sweep therefore converts the
     * whole download from "736 chances to wedge" into "736 chances to abort",
     * and an abort is a diagnosis.
     */
    uint32_t tcm_backplane_sweep_pages;
    /* Pages that answered. Equal to _pages on success; on a failure this is
     * the count that survived and _last_address is the last GOOD one, so the
     * killing page is _last_address + the window granule. */
    uint32_t tcm_backplane_sweep_done;
    uint32_t tcm_backplane_sweep_last_address;
    /* NTSTATUS as an unsigned word: a driver-side refusal (a window move that
     * would not read back). A sweep killed by the CHIP does not set this --
     * it bugchecks, and _done is the evidence. */
    uint32_t tcm_backplane_sweep_status;
    /* The words read at the first and last swept page, so a sweep that
     * "succeeds" against a region that returns a constant is visible. */
    uint32_t tcm_backplane_sweep_first_word;
    uint32_t tcm_backplane_sweep_last_word;

    /* Was version 18's explicit tail padding. Version 19 appends past it, so
     * it is now interior; it keeps its offset and its name because an
     * 1048-byte record on disk still has it there. */
    uint32_t reserved15;

    /*
     * ---- Appended in version 19 (2026-08-05). Version 18's whole size, 1048,
     * is where this block starts, and the _Static_assert below pins it. ----
     *
     * THE SIZING QUIRK'S PRECONDITION GATE. 0.32.0.0 turned the quirk on by
     * default, which means it now issues MMIO on the ordinary boot path, on
     * the function whose BAR2 access wedged this machine on 2026-08-01. The
     * gate is what makes that defensible, and these two fields are how a boot
     * says which way the gate went -- including on the boot where it refused,
     * which would otherwise be indistinguishable from "the quirk ran and
     * changed nothing".
     */
    /* enum apple_bcm_wifi_sizing_quirk_precondition. 0 = every precondition
     * held and the quirk was issued. */
    uint32_t sizing_quirk_precondition;
    /* PCI config 0x04 (Command/Status) read IMMEDIATELY before the first
     * quirk access, not at plan time. Memory Space Enable is bit 1 of the low
     * half; an all-ones value means the function has left the bus. */
    uint32_t sizing_quirk_command_status;

    /*
     * ---- Appended in version 20 (2026-08-05). ----
     *
     * BRCMF_C_GET_VERSION's reply, as the INTEGER it actually is: the D11
     * chanspec io type (cfg80211.c:8587-8593). 1 = D11N, anything else =
     * D11AC, 0 = never read. It decides how every chanspec this device
     * reports must be decoded, and until 0.32.0.0 this driver logged the
     * bytes as a string and discarded the value.
     */
    uint32_t firmware_io_type;
    uint32_t reserved16;

    /*
     * ---- Appended in version 21 (2026-08-05). ----
     *
     * THE SIZING QUIRK'S STAGED OPT-IN AND ITS CRASH BREADCRUMB.
     *
     * REPORTED (by the operator, 2026-08-05; this project holds no trace that
     * attributes it): the quirk was turned off because it had caused a fault
     * at driver load time. The host archive DOES contain a matching fault --
     * 13 synchronous external aborts, all AppleBcmWifi.sys RVA 0x11084, all
     * FAR 0x5c20f0000 (BAR0 + 0, the dynamic window's page offset 0), all one
     * image (0x7e000), 2026-08-03 20:50 to 2026-08-04 22:03 -- but nothing on
     * the host records which knob was armed at the time, so the attribution
     * to this quirk is REPORTED, not measured.
     *
     * That fault is NOT at the quirk's own addresses (BAR0+0x2120/0x2124, the
     * fixed aperture); it is at the windowed page, which is the first MMIO
     * HwIdentify issues. That is the "damage lands one start LATE" shape the
     * 0.20/0.21 history already describes.
     *
     * sizing_quirk_level  which stage was permitted this start (0 off,
     *                     1 probe-only, 2 full write-back).
     * sizing_quirk_step   how far THIS start got. Written to the registry
     *                     BEFORE each access, so a start that dies mid-quirk
     *                     still says which access killed it.
     * sizing_quirk_prior_step  the same value recovered from the registry at
     *                     the NEXT start. This is the field that names the
     *                     killing access after a bugcheck, because a
     *                     bugcheck loses everything that was only in memory.
     */
    uint32_t sizing_quirk_level;
    uint32_t sizing_quirk_step;
    uint32_t sizing_quirk_prior_step;
    uint32_t reserved17;

    /* ---- Appended in version 22 (2026-08-05). ----
     * The firmware boot interrupt is sampled around the CA7 release. Newer
     * Broadcom firmware may clear MAILBOXINT before an MSI ISR reads it, so
     * the delivery edge itself is the proof; a zero mailbox word is not a
     * spurious interrupt in message-signaled mode. */
    uint32_t firmware_boot_interrupts_before;
    uint32_t firmware_boot_interrupts_after;
    uint32_t firmware_boot_interrupt_observed;
    uint32_t reserved18;

    /* ---- Appended in version 23 (2026-08-05). ----
     * Exact receipt for brcmf_pcie_attach()'s mandatory native TCM sizing
     * transaction. The write is a write-back of the value just read; no BAR
     * geometry constant is invented. windowed_core says config 0x80 selected
     * PCIe2 before the indirect access, which is a required part of the
     * hardware transaction: the fixed +0x2000 alias returns the same register
     * value but was measured not to trigger the sizing side effect. */
    uint32_t tcm_native_size_value;
    uint32_t tcm_native_size_applied;
    uint32_t tcm_native_size_windowed_core;
    uint32_t reserved19;

    /* ---- Appended in version 24 (2026-08-05). ----
     * Persist the KMDF D0 boundary that separates resource preparation from
     * interrupt connection. A machine that dies on the first post-connect TCM
     * read can now prove whether the upstream attach reset ran after the real
     * power transition, what it returned, and which state it entered from. */
    uint32_t d0_entry_count;
    int32_t d0_attach_status;
    uint32_t d0_previous_state;
    uint32_t d0_attach_complete;

    /* ---- Appended in version 25 (2026-08-05). ----
     * A wrapper's architectural up bits are not sufficient proof that the
     * direct BAR2 TCM decoder survived the D0 transition. Record the explicit
     * non-asserting FGC/CLK re-arm that establishes the decoder before the
     * first BAR2 write, including the exact wrapper state on both sides and
     * its terminal status. */
    uint32_t d0_sys_mem_reinit_entered;
    int32_t d0_sys_mem_reinit_status;
    uint32_t d0_sys_mem_ioctl_before;
    uint32_t d0_sys_mem_reset_ctl_before;
    uint32_t d0_sys_mem_ioctl_after;
    uint32_t d0_sys_mem_reset_ctl_after;

    /* ---- Appended in version 26 (2026-08-06). ----
     *
     * THE POWER/CLOCK DOMAIN, WHICH NOTHING IN THIS PROJECT HAS EVER READ.
     *
     * "Wrapper reads up, decode dead" is the signature of a gated power
     * domain: the AI wrapper registers answer from the always-on backplane
     * while the SRAM array and the PCIe2 core's BAR2 claim logic sit behind a
     * gate. m1n1's tracer -- written by watching macOS drive THIS silicon --
     * names the fields at PCIe2 + 0x1e0/0x1e8
     * (m1n1/proxyclient/hv/trace_wlan.py:244-276): CLK_CTL carries
     * FORCEALP/FORCEHT/HAVEHT/BP_ON_HT, PWR_CTL carries PWRON_DMN0-4 and
     * ST_DMN0-4, and config 0xA8 is the CLK_CTL_ST shadow. brcmfmac touches
     * none of them, so this driver inherited a model with no power management
     * in it at all.
     *
     * Four samples, because the question is a DIFFERENCE, not a value:
     *   _prepare      end of PrepareHardware, before any power transition
     *   _d0_pre       EvtDeviceD0Entry, before the native attach reset
     *   _d0_post      EvtDeviceD0Entry, after the reset + sys_mem re-arm
     *   _predownload  immediately before the first BAR2 TCM transaction
     * If ST_DMN0-4 or HAVEHT differ between a live m1n1 read and the
     * _predownload sample,
     * the mechanism is found and the fix is a domain request rather than
     * more reset choreography. If all four are identical to the m1n1 live
     * state, the domain theory is dead and this block says so once and for
     * all.
     *
     * The *_valid words are route receipts, not booleans: see
     * APPLE_BCM_WIFI_POWER_DOMAIN_* below. A refusal must never be
     * indistinguishable from a register that genuinely reads zero.
     */
    uint32_t clk_ctl_prepare;
    uint32_t pwr_ctl_prepare;
    uint32_t cfg_clk_ctl_st_prepare;
    uint32_t power_domain_prepare_valid;

    uint32_t clk_ctl_d0_pre;
    uint32_t pwr_ctl_d0_pre;
    uint32_t cfg_clk_ctl_st_d0_pre;
    uint32_t power_domain_d0_pre_valid;

    uint32_t clk_ctl_d0_post;
    uint32_t pwr_ctl_d0_post;
    uint32_t cfg_clk_ctl_st_d0_post;
    uint32_t power_domain_d0_post_valid;

    uint32_t clk_ctl_predownload;
    uint32_t pwr_ctl_predownload;
    uint32_t cfg_clk_ctl_st_predownload;
    uint32_t power_domain_predownload_valid;

    /*
     * THE PUBLISH THAT CLOSES THE BLIND WINDOW.
     *
     * MEASURED 2026-08-06: the 0.38 record recovered from the guest stopped
     * at stage 9 with tcm_gate NOT_REACHED -- and that was NOT proof the
     * download never ran. Between AppleBcmWifiHwRecordTcmPlan() (which stamps
     * tcm_gate in memory) and the first TCM read there is no publish at all,
     * so a machine that dies inside the copy leaves behind the record
     * EvtDeviceD0Entry flushed, and "died mid-download" is indistinguishable
     * from "never reached the download". This word is stamped and FLUSH
     * published immediately before the first BAR2 transaction, so that
     * ambiguity cannot recur.
     */
    uint32_t download_reached;
#define APPLE_BCM_WIFI_DOWNLOAD_NOT_REACHED 0u
/* The TCM route was evaluated and the direct-BAR2 attempt was REFUSED. The
 * machine survives this; the record below it is complete and readable. */
#define APPLE_BCM_WIFI_DOWNLOAD_REFUSED_UNARMED 1u
/* Armed. The next instruction after the flush is the first BAR2 transaction.
 * A record that stops here means the aperture killed the guest. */
#define APPLE_BCM_WIFI_DOWNLOAD_ARMED 2u
    uint32_t reserved20;
    uint32_t reserved21;
    uint32_t reserved22;

    /* ---- Appended in version 27 (2026-08-06). ----
     * Receipts for the UNCONDITIONAL sys_mem reset->up edge.
     *
     * MEASURED in m1n1 before any driver ran: this core is found HELD IN
     * RESET and the reset->up transition is what arms the BAR2 decoder.
     * Windows inherits it already OUT of reset, so 0.39's "deassert only a
     * reset that was already present" guard skipped the RESET_CTL write
     * entirely, performed no transition, and reported success. These two
     * words are how a future reader tells "the edge happened" apart from
     * "the driver wrote IOCTL twice and called it an edge".
     *
     * d0_sys_mem_reset_asserted is the RAW RESET_CTL read back between the
     * assert and the deassert, not a boolean: a dropped assert must not be
     * able to look like a completed edge.
     */
    uint32_t d0_sys_mem_reset_asserted;
    uint32_t d0_sys_mem_edge_performed;
    uint32_t reserved23;
    uint32_t reserved24;

    /* ---- Appended in version 28 (2026-08-06). ----
     * The SECOND sys_mem edge, run at the last instruction before the
     * firmware copy so that nothing at all sits between the transition and
     * the first BAR2 access.
     *
     * Kept separate from the d0_sys_mem_* block on purpose: both edges are
     * interesting, and a single set of fields would have let the second
     * silently overwrite the first -- which is exactly the ambiguity that
     * made 0.39's "successful" no-op re-arm readable as a real edge.
     */
    uint32_t tcm_reedge_entered;
    int32_t tcm_reedge_status;
    uint32_t tcm_reedge_reset_asserted;
    uint32_t tcm_reedge_performed;

    /* ---- Appended in version 29 (2026-08-06). ----
     *
     * THE BISECTION. Read BAR2 + RamBase at three points and record which
     * reads were ATTEMPTED and which RETURNED.
     *
     * Every one of these reads is the instruction that has taken this machine
     * down eleven times. That is the point. `tcm_probe_attempted` is stamped
     * and FLUSHED *before* each read is issued, and `tcm_probe_succeeded`
     * only after it returns -- so a boot that dies inside a probe leaves a
     * record saying exactly which probe it died in. Attempted-but-not-
     * succeeded is the measurement.
     *
     * The reads are on a path that was going to die at the copy anyway, so
     * they cost nothing and convert "it still faults" into "it faults between
     * point N and point N+1". Skipped entirely when TcmDirectArmed is 0, so a
     * stability boot stays stable.
     */
    uint32_t tcm_probe_attempted;
    uint32_t tcm_probe_succeeded;
    uint32_t tcm_probe_value_d0;
    uint32_t tcm_probe_value_download;
    uint32_t tcm_probe_value_reedge;
    uint32_t reserved25;
    uint32_t reserved26;
    uint32_t reserved27;

    /* ---- Appended in version 30 (2026-08-06). ----
     *
     * THE CA7 WRAPPER, ACTUALLY READ THIS TIME.
     *
     * firmware_arm_ioctl_post / firmware_arm_reset_ctl_post have been
     * HARDCODED to 0xffffffff since 0.20.0.0 -- a "not attempted" sentinel,
     * because reading the ARM wrapper through the dynamic BAR0 window
     * bugchecked that version (ESR 0x92000010, FAR 0x5c20f0408). Anyone
     * reading the record saw all-ones and reasonably concluded the core was
     * unreachable. It was never read.
     *
     * MEASURED 2026-08-06 in m1n1: the CA7 wrapper at 0x18120000 answers
     * from COLD -- IOCTL 0x00000000, RESET_CTL 0x00000001, i.e. present and
     * held in reset. It is also INDEPENDENT of sys_mem: the sys_mem edge
     * that opens BAR2 leaves CA7 at RESET_CTL 1, so "the edge fixes it",
     * true for everything else this week, is false here. And writing
     * IOCTL=0x1 then RESET_CTL=0 releases it cleanly, first try.
     *
     * So the reads are safe and the sentinel is retired. Expect:
     *   before the release   IOCTL 0x00000000  RESET_CTL 0x00000001
     *   after  the release   IOCTL 0x00000001  RESET_CTL 0x00000000
     * Anything else names the problem on the spot: a release that did not
     * land, versus a core that runs and still publishes nothing.
     *
     * arm_state_valid is a receipt, not a boolean -- see
     * APPLE_BCM_WIFI_ARM_STATE_* below. A read that was refused must never
     * be indistinguishable from a register that genuinely reads zero.
     */
    uint32_t arm_ioctl_before;
    uint32_t arm_reset_ctl_before;
    uint32_t arm_ioctl_after;
    uint32_t arm_reset_ctl_after;
    uint32_t arm_state_valid;
    uint32_t arm_wrapper_address;
    uint32_t reserved28;
    uint32_t reserved29;

    /* ---- Appended in version 31 (2026-08-06). ----
     *
     * COLD OR WARM. The single most load-bearing distinction on this part,
     * and until now the record could not express it.
     *
     * MEASURED 2026-08-06: 0.44 survived a live `pnputil /add-driver
     * /install` and wrote the whole 2.27 MB image, then faulted at
     * BAR2 + 0x200000 on the next COLD boot. Same binary, same machine,
     * within the hour. "Direct BAR2 works" is therefore true warm and false
     * cold -- and every record before this one had to have that fact
     * supplied by whoever ran it, from memory, after the fact.
     *
     * KeQueryInterruptTime() is 100 ns units since boot and needs no
     * hardware. A start a few seconds after boot is the cold path; one
     * minutes or hours in is an install or a devnode restart on a system
     * that has been running. That is not a perfect classifier and it is not
     * meant to be -- it is a receipt, so the next reader can tell the two
     * apart without being told.
     */
    uint64_t start_uptime_100ns;
    uint32_t reserved30;
    uint32_t reserved31;

    /* ---- Appended in version 32 (2026-08-06). ----
     *
     * HOW FAR THE DOWNLOAD GOT. Stamped and FLUSHED at each step, so the
     * record can name the last one completed.
     *
     * MEASURED 2026-08-06, 0.48 gen 57: the backplane route carried the whole
     * image -- 555 window moves, 2270871 bytes, both exactly as predicted --
     * and the record still could not say what happened next, because the last
     * publish inside AppleBcmWifiHwDownloadFirmware() sits 316 lines before
     * its end. The read-back, the shared-word zero, the NVRAM placement, the
     * signed trailer and the CA7 release all ran, or did not, invisibly.
     *
     * firmware_image_readback_ok = 0 in that record is therefore NOT evidence
     * the read-back failed: it is the value at a flush that happened before
     * the read-back was attempted. Exactly the trap tcm_first_write_performed
     * set, one stage further down.
     *
     * The deduction that IS available: AppleBcmWifiSetStage(FIRMWARE_
     * DOWNLOADED) runs the instant DownloadFirmware returns, and it
     * publishes. stage stayed 9. So the function never returned -- the guest
     * died inside it, after the pre-read-back flush.
     */
    uint32_t download_step;
    uint32_t reserved32;
    uint32_t reserved33;
    uint32_t reserved34;

    /* ---- Appended in version 33 (2026-08-06). ----
     *
     * IS THE CORE EXECUTING AT ALL?
     *
     * MEASURED 2026-08-06, 0.49 gen 66, FwUpTimeoutMs 60000: the image is
     * written over the backplane route and READ BACK VERIFIED in SRAM, the
     * signed trailer is placed, the CA7 is released -- arm_ioctl 0x21 -> 0x01,
     * CPUHALT cleared on a core already out of reset, all four reads
     * window-verified (arm_state_valid 0xF) -- the driver waits a full minute,
     * and the top-of-RAM word at RamBase+RamSize-4 never moves. The guest
     * stays up throughout. Every host-side responsibility now checks out.
     *
     * That leaves one question the record cannot currently answer: is the
     * core running and writing somewhere we are not looking, or is it not
     * running at all? Those need completely different fixes -- a wrong entry
     * point or load base versus a signed-boot rejection -- and guessing
     * between them costs a cut each.
     *
     * So sample four words BEFORE the release and again AFTER the wait times
     * out, and record which changed:
     *
     *   [0] RamBase                    the first word of the image / entry
     *   [1] RamBase + RamSize - 4      the shared-info word the poll watches
     *   [2] firmware_vstatus_address   the signed bootloader's verdict area
     *   [3] firmware_trailer_address   the rTLV trailer itself
     *
     * ANY bit set in post_release_changed means the core executed. None set,
     * with the image verified beneath it, means it never started -- and then
     * the signed trailer's acceptance is the thing to chase, not the entry
     * point. Both reads go through the selected backend, so on the backplane
     * route this costs no BAR2 transaction and cannot abort.
     */
    uint32_t post_release_offsets[4];
    uint32_t post_release_before[4];
    uint32_t post_release_after[4];
    uint32_t post_release_changed;
    uint32_t post_release_sampled;

    /* ---- Appended in version 34 (2026-08-06). ----
     *
     * THE MSGBUF LAYER, INSTRUMENTED. NOTHING HERE CHANGES RING BEHAVIOUR.
     *
     * MEASURED 2026-08-06, 0.52 gen 69: the radio RUNS. The image is resident
     * and read-back verified in SRAM, signed boot completes (signed_step 18),
     * firmware_status 0, and the firmware publishes its shared-info pointer --
     * firmware_shared_word_last moved from the seeded 0xe9bf1640 to 0x0043b800
     * on its own. The rings then build cleanly (ring_status 0), GET_VERSION is
     * issued, and nothing comes back: stage 13 GET_VERSION_COMPLETE with
     * terminal_status 0xC00000B5 STATUS_IO_TIMEOUT.
     *
     * This is NOT an interrupt-wait bug. AppleBcmWifiHwIoctl()'s bounded wait
     * calls AppleBcmWifiHwServiceRings() itself on every iteration when no
     * interrupt has been seen, and no interrupt ever has been on this platform
     * (firmware_boot_interrupts_before/_after 0, _observed 0). The driver is
     * its own completion drain. Also measured after the timeout:
     * firmware_mailbox_probe = 0, a genuine read of PCIe2 MAILBOXINT through
     * the fixed alias -- the firmware never raised the doorbell bit either.
     *
     * So the record has to separate three worlds that today all read
     * identically, as "the IOCTL timed out":
     *
     *   1. The firmware never saw the doorbell. The host write index advanced
     *      and the doorbell was written, but the device read index never
     *      moves and the device write index never moves. Chase the doorbell
     *      ADDRESS and VALUE -- doorbell_address / doorbell_value are here so
     *      the register actually written is in the record rather than
     *      re-derived from Reg.H2DMailbox0 by whoever reads it.
     *   2. The completion landed and nobody read it. The device's D2H write
     *      index moved -- so firmware answered -- but service_rings_messages
     *      stayed 0. Then the ring geometry (depth, item_len, the TCM index
     *      addresses) is what is wrong, not the doorbell.
     *   3. The submit path never ran at all. Nothing moves and
     *      MSGBUF_SUBMIT_SITE_REACHED is clear.
     *
     * PACKING. Each index word carries BOTH ends of that ring, because one
     * half alone cannot tell those worlds apart and two half-words cost the
     * same as one:
     *
     *   h2d_write_index_*  low 16 = the HOST write index, high 16 = the
     *                      DEVICE read index, both read back FROM TCM
     *                      (H2D_CONTROL_SUBMIT).
     *   d2h_read_index_*   low 16 = the HOST read index, high 16 = the
     *                      DEVICE write index, both read FROM TCM
     *                      (D2H_CONTROL_COMPLETE).
     *
     * The low half is exactly the field its name says. The high half is its
     * counterpart, and it is the one that answers "did the firmware move".
     * Reading back from TCM rather than reporting Ring->State is deliberate:
     * the cached host index proves only that this driver incremented a
     * variable, which is the class of phantom this project has now paid for
     * seven times. Reading it back proves the index reached device-visible
     * memory.
     *
     * WHEN EACH IS TAKEN.
     *   _before      LATCHED ONCE, immediately before the FIRST doorbell
     *                write -- the msgbuf layer's first device-visible action.
     *                Never overwritten afterwards, so it is a true baseline.
     *   _after       immediately after EVERY doorbell write, so it ends up
     *                holding the state at the last one.
     *   _at_timeout  in AppleBcmWifiHwIoctl()'s timeout branch, AFTER the
     *                full bounded wait has expired. THIS is the sample that
     *                decides world 2. An _after taken microseconds after the
     *                doorbell cannot show a completion that arrives
     *                milliseconds later; only this one spans the wait.
     *
     * EVERY FIELD CAN SAY "I WAS NOT TAKEN". msgbuf_sampled carries a receipt
     * per half per sample point, gated on TcmRead16 actually returning TRUE,
     * so a refused window move can never be read as an index of zero.
     *
     * The counters are LONGs incremented with Interlocked in the hardware
     * block and copied into the record at publish time, exactly like
     * window_readback_mismatches -- so they are never torn and never stale.
     *
     * WHY BOTH DRAIN PATHS ARE COUNTED. AppleBcmWifiHwServiceRings() and
     * AppleBcmWifiHwPollService() take the SAME single-drainer token
     * (hw->DrainBusy), and the poll timer is started before GET_VERSION is
     * issued. So "service_rings_messages == 0" on its own is ambiguous
     * between "nobody consumed the completion" and "the poll timer consumed
     * it first", and a sweep count that stays flat while the pass count
     * climbs means the token is being lost to the other path rather than the
     * ring being empty. passes counts ENTRIES (before the gate); sweeps
     * counts the drains that actually ran (after it); drain_collisions is the
     * shared token-contention counter. passes - sweeps - collisions is the
     * refusals that were neither.
     */
    uint32_t h2d_write_index_before;
    uint32_t h2d_write_index_after;
    uint32_t d2h_read_index_before;
    uint32_t d2h_read_index_after;
    uint32_t doorbell_address;
    uint32_t doorbell_value;
    uint32_t doorbell_writes;
    uint32_t service_rings_passes;
    uint32_t service_rings_messages;
    uint32_t service_rings_sweeps;
    uint32_t poll_service_passes;
    uint32_t poll_service_messages;
    uint32_t drain_collisions;
    uint32_t h2d_write_index_at_timeout;
    uint32_t d2h_read_index_at_timeout;
    uint32_t msgbuf_sampled;

    /* ---- Appended in version 35 (2026-08-06). ----
     *
     * WHICH PUBLISH WROTE THIS RECORD. THE EIGHTH PHANTOM, AND v34 BUILT IT.
     *
     * MEASURED 2026-08-06, 0.53 gen 93, machine alive: stage 12
     * COMMON_RINGS_READY, terminal_status 0, msgbuf_sampled 0xB033 --
     * SUBMIT_SITE_REACHED, BEFORE_LATCHED, all four before-halves, and
     * FIRST_DOORBELL_FLUSHED all set, DOORBELL_ARMED CLEAR, doorbell_writes 0.
     *
     * That was read as "the submit path ran and then something between the
     * flush and the doorbell returned or faulted". IT IS NOT. Look at the
     * order in AppleBcmWifiRingSubmitLocked(): FIRST_DOORBELL_FLUSHED is set
     * BEFORE AppleBcmWifiHwPublishTelemetryNow(), and DOORBELL_ARMED is set
     * inside AppleBcmWifiRingDoorbell(), which runs AFTER it. So the record
     * that flush writes ALWAYS has FIRST_DOORBELL_FLUSHED set and
     * DOORBELL_ARMED clear, whatever happens next. Nothing sits between them
     * except the flush itself.
     *
     * DOORBELL_ARMED clear in that record therefore says NOTHING about
     * whether the doorbell was written. It is the same trap download_step was
     * added for -- "firmware_image_readback_ok = 0 is the value at a flush
     * that happened before the read-back was attempted" -- rebuilt one layer
     * up, by the very version that was supposed to end this class of error.
     *
     * WHAT gen 93 ACTUALLY ESTABLISHES, and it is still worth having:
     *   - the msgbuf layer reached its first submit;
     *   - the host write index reached TCM and read back as 1;
     *   - the device read index genuinely was 0 (receipted, not assumed);
     *   - AND NO PUBLISH HAPPENED AFTERWARDS. The failure path in
     *     EvtDeviceD0EntryPostInterruptsEnabled sets terminal_status to the
     *     failure code and publishes; terminal_status is still 0, the value
     *     EvtDeviceD0Entry's successful attach left. So
     *     AppleBcmWifiStartInterruptDependentPhase() NEVER RETURNED.
     *
     * THE FIX IS GENERAL, NOT LOCAL. Any flush placed mid-path leaves a
     * record whose later fields are all zero, and no amount of care at one
     * call site prevents the next one. So the record now says WHO WROTE IT:
     *
     *   publish_count      every publish attempt, refused ones included
     *   publish_last_site  the site code of the publish that wrote THIS image
     *
     * With those two, a reader can never again mistake a mid-flight snapshot
     * for a terminal record: everything stamped after publish_last_site is
     * unmeasured BY CONSTRUCTION, and the site says exactly where the cut is.
     *
     * AND THE PRE-DOORBELL FLUSH IS NO LONGER THE LAST WORD. A second flush
     * follows the first doorbell, so the pair brackets it:
     *   last site = PRE_FIRST_DOORBELL   -> stopped at or before the doorbell
     *   last site = POST_FIRST_DOORBELL  -> the doorbell completed; look later
     *
     * doorbell_attempts / doorbell_completions straddle the Pcie2Write32
     * itself, so "the MMIO write did not return" is separable from "execution
     * never got there" -- which is the question gen 93 could not answer and
     * which no single receipt bit can.
     *
     * datapath_step is the ordered marker through AppleBcmWifiHwStartDatapath,
     * the region gen 93 stopped somewhere inside. It is published WITHOUT
     * ZwFlushKey: the value still reaches the hive lazily, and on a machine
     * that stays alive that is enough, while six synchronous hive flushes
     * inside a PnP start callback would be a new hazard of exactly the kind
     * this driver keeps discovering the hard way.
     */
    uint32_t publish_count;
    uint32_t publish_last_site;
    uint32_t submit_site_entries;
    uint32_t doorbell_attempts;
    uint32_t doorbell_completions;
    uint32_t datapath_step;
    uint32_t datapath_event_posted;
    uint32_t datapath_rx_posted;

    /* ---- Appended in version 36 (2026-08-06). ----
     *
     * THE TRAJECTORY, NOT JUST THE ENDPOINT -- AND A RECORD THAT SURVIVES THE
     * RETRY THAT FOLLOWS IT.
     *
     * MEASURED 2026-08-06, 0.54 gen 96: publish_last_site 10
     * (RELEASE_HARDWARE), publish_count 25, datapath_step 0,
     * submit_site_entries 0, msgbuf_sampled 0, stage 10, terminal_status
     * 0xC00000A3. The site did its job immediately -- that record was written
     * by AppleBcmWifiSetTeardownStage(), i.e. it is a POST-MORTEM from the
     * unwind, not a snapshot of the start. But it also exposed two gaps.
     *
     * GAP 1: publish_count 25 is a number with no shape. Twenty-five
     * publishes for a start that never reached the datapath is either
     * completely normal (PrepareHardware alone stamps eight stages, the
     * download stamps seven steps, the unwind stamps up to six) or a loop,
     * and the record could not say which. publish_site_history is the last
     * sixteen sites in order, newest at index 15, so the shape of the run is
     * in the record: a healthy start reads as a rising staircase, a retry
     * loop repeats, and a run that died mid-path simply stops.
     *
     * GAP 2, AND IT IS THE ONE BLOCKING PROGRESS. Every start writes the same
     * registry value, so each retry DESTROYS the record of the attempt before
     * it. Generation 93 -- the only run that ever reached the msgbuf layer --
     * was overwritten by 94, 95 and 96 before it could be read a second time.
     * On a device that PnP retries after every failure, the informative run is
     * ALWAYS the one that gets overwritten, because it is always first.
     *
     * So every publish is now ALSO mirrored into one of four generation-keyed
     * slots, AppleBcmWifiStartTelemetryGen0..3, chosen by start_generation % 4.
     * Four consecutive starts therefore survive in full, and a retry storm
     * becomes four complete records instead of one wreck. The mirror is
     * written under the SAME already-open key, so it costs one extra value
     * assignment and no extra open, close or flush -- deliberately, after
     * 0.53 taught this driver that instrumentation which changes the cost of
     * the path it measures is not instrumentation.
     *
     * Note the mirror happens on EVERY publish, not only terminal ones. That
     * is the whole point: generation 93 never reached a terminal publish at
     * all -- it never returned -- and a mirror that only ran at the end would
     * have preserved precisely nothing about the one run that mattered.
     */
    uint8_t publish_site_history[16];

    /* ---- Appended in version 37 (2026-08-06). ----
     *
     * THE FIRST SIXTEEN ENTRIES WERE FALLING OFF THE FRONT.
     *
     * MEASURED 2026-08-06, 0.55 gen 97 and 0.56 gen 98: publish_count 25
     * against a sixteen-deep window, so NINE entries had already been
     * discarded -- every one of them from PrepareHardware, which alone stamps
     * eight stages. Both traces began at D0_ENTRY_ATTACH not because that is
     * where the run began but because that is where the window started.
     *
     * That is derivable (publish_count > depth means entries were dropped)
     * but it is exactly the kind of derivation this project keeps getting
     * wrong under time pressure, and it made the one genuinely ambiguous
     * question -- were there five download-step publishes or six? -- turn on
     * whether a byte at the front had been pushed off. Sixteen more bytes
     * removes the ambiguity for any start that publishes fewer than 32 times,
     * which is every start observed so far.
     *
     * The two arrays are read as ONE sequence: publish_site_history first,
     * then publish_site_history_ext, oldest to newest. They are separate
     * fields only because this record appends and never inserts.
     */
    uint8_t publish_site_history_ext[16];

    /* ---- Appended in version 38 (2026-08-06). ----
     *
     * PHANTOM #11: A STEP NAMED AFTER AN ACTION THAT IS CONDITIONAL, STAMPED
     * UNCONDITIONALLY. 0.54 introduced it; this block is the correction.
     *
     * MEASURED 2026-08-06, 0.58 gen 109, COLD boot, guest alive throughout --
     * and the best-posed record this driver has ever produced:
     *
     *   post_release_changed 0xE   signed_step 18 COMPLETE
     *   shared_word_last 0x004c2800 (moved)   firmware_vstatus populated
     *   datapath_step 7 COMPLETE   event_posted 8   rx_posted 256
     *   doorbell_address 0x0a20 (the CORRECT 64-bit register)
     *   doorbell_writes / attempts / completions  266 / 266 / 266
     *   h2d control ring:  host 1 -> 10,  DEVICE READ INDEX 0 THROUGHOUT
     *   d2h control ring:  host 0, device 0
     *   service_rings 1000 passes / 987 sweeps / 0 messages
     *   poll_service 334 passes / 0 messages,  drain_collisions 332
     *   msgbuf_sampled 0x7FFFFF -- every receipt fired
     *
     * The firmware is ALIVE and CONSUMES NOTHING. Ten control requests
     * published to TCM, 266 doorbells to the right register, every MMIO write
     * returned, and the device read index never left zero.
     *
     * datapath_step 7 was read as proof that host-ready had been signalled.
     * IT IS NOT. AppleBcmWifiHwStartDatapath() writes H2DMailbox1 only when
     * the firmware advertised HOSTRDY_DB1 in its shared flags -- and the
     * HOST_READY_DONE marker and hw->HostReady = TRUE both sit OUTSIDE that
     * if/else. So the step proves the BRANCH WAS REACHED, never that the
     * doorbell was written, while being named for the doorbell. If the flag
     * is absent the driver silently skips host-ready, declares itself ready,
     * and posts into a firmware that was never told to start.
     *
     * That is the eleventh value in this driver to read as a measurement
     * while being unmeasured, and the fourth this instrumentation effort
     * created rather than found. The pattern is identical every time: a
     * receipt placed where control flow always reaches it, describing
     * something that only sometimes happens.
     *
     * NOTHING HERE CHANGES BEHAVIOUR BY DEFAULT. The shared flags word is
     * recorded so the next record can simply be read; the host-ready write
     * gets its own receipt so "reached" and "signalled" stop being the same
     * bit. HostReadyForce (REG_DWORD, default 0) exists so the hypothesis can
     * be tested in the SAME boot cycle rather than costing another build --
     * and when it is used, host_ready_state says so, because a forced write
     * must never be mistaken for one the firmware asked for.
     */
    uint32_t firmware_shared_flags;
    uint32_t firmware_shared_version;
    uint32_t host_ready_state;
    uint32_t host_ready_mailbox_address;

    /* ---- Appended in version 39 (2026-08-06). ----
     *
     * PHANTOM #12: A FIELD NAMED _ms THAT IS ARITHMETIC OVER A LOOP COUNTER.
     *
     * MEASURED 2026-08-06, five cold boots fully diffed. Of ~380 fields,
     * EXACTLY ONE non-outcome field separates the two successes from the
     * three failures: firmware_wait_ms, 1000 versus 5250. pwr_ctl, clk_ctl,
     * both power-domain validity masks, the whole CA7 block (arm_ioctl 0x21
     * -> 0x01, arm_state_valid 0xF), the seed status, the boot path, the
     * image read-back and the derived RAM size are BYTE-IDENTICAL across
     * every success and every failure. The power-domain block finally got the
     * success/failure comparison it was built for in 0.40 and the answer is
     * that it does not vary.
     *
     * But firmware_wait_ms is not a clock. It is
     *
     *     FW_SETTLE_MS + (iterations) * FW_POLL_INTERVAL_MS
     *   = 250 + n * 50
     *
     * so 1000 means fifteen poll iterations and 5250 means all one hundred --
     * the full 5000 ms default timeout. It is quantised to 50 ms, it is
     * NOMINAL rather than elapsed, and it silently excludes the real cost of
     * each iteration's TcmRead32, which on the backplane route is several
     * config-space transactions. A hundred of those is not free, so true
     * elapsed time is strictly greater than this number by an unknown margin.
     *
     * The consequence for the work in hand: every success reads exactly 1000,
     * so a ten-boot run would produce a CONSTANT rather than the distribution
     * of firmware start-up time it is being run to measure. That is the
     * difference between "the timeout is too short" and "the timeout is
     * irrelevant", and the derived field cannot express it.
     *
     * So: real elapsed time, from KeQueryInterruptTime across the whole wait,
     * in the same 100 ns units start_uptime_100ns already uses.
     *
     * AND THE TIMEOUT ACTUALLY IN FORCE. FwUpTimeoutMs is read into a LOCAL,
     * clamped to [1000, 60000], and never recorded. A 60000 ms retest whose
     * record shows a failure is therefore unverifiable from the record alone
     * -- there is no way to confirm the knob took effect without trusting a
     * log line. This driver has been caught by a knob believed set and not in
     * force before; the value that was used is now in the record beside the
     * result it produced.
     */
    uint64_t firmware_wait_elapsed_100ns;
    uint32_t firmware_wait_timeout_ms;
    uint32_t reserved39;

    /* ---- Appended in version 40 (2026-08-06). ----
     *
     * WHAT THE CA7 IS DOING WHEN THE WAIT GIVES UP.
     *
     * MEASURED 2026-08-06, seven cold boots: 2 successes, 5 failures, and the
     * failures split into TWO MODES that nothing upstream distinguishes:
     *
     *   post_release_changed 0x4  (gens 125, 127, +1): the CA7 ran, wrote
     *       0xfffff000 / 4 / 1 into the verdict area, and stopped. The shared
     *       word stayed seeded and the trailer was never consumed.
     *   post_release_changed 0x0  (gens 126, 132): the CA7 wrote NOTHING AT
     *       ALL -- gen 132 across a full THIRTY SECONDS, six times the
     *       default timeout, 600 poll iterations.
     *
     * And the release itself is not the variable: arm_ioctl_before 0x21 ->
     * arm_ioctl_after 0x01 with arm_state_valid 0xF is byte-identical on
     * every success and every failure. CPUHALT set going in, cleared coming
     * out, all four reads window-verified, every time.
     *
     * So the CA7 is released identically and then does one of three things,
     * and the record samples its wrapper exactly twice -- both times BEFORE
     * any of that has happened. The state at the END of the wait has never
     * been read.
     *
     * That is the measurement that separates the modes:
     *
     *   still out of reset, CPUHALT clear  -> the core is executing and stuck
     *       somewhere that writes none of the four watched words. A wrong
     *       entry point or a spin, not a rejection.
     *   back in reset, or CPUHALT re-set   -> the core faulted or a watchdog
     *       pulled it down. Then 0xfffff000 is a rejection verdict written on
     *       the way out, and the prc=0x0 mode is one that never got far
     *       enough to write even that.
     *
     * Those need completely different fixes, and guessing between them has
     * cost this project a cut every previous time.
     *
     * Read through the same backplane route and the same window-discipline
     * cross-check as the other two samples -- the windowed page is compared
     * against the FIXED PCIe2 alias at BAR0+0x2000, so a window that failed
     * to move reports itself instead of returning some other core's registers
     * as the ARM's.
     */
    uint32_t arm_ioctl_at_timeout;
    uint32_t arm_reset_ctl_at_timeout;
    uint32_t reserved40;
    uint32_t reserved41;

    /* ---- Appended in version 41 (2026-08-06). ----
     *
     * THE SECOND GATE, FOR THE BACKPLANE TCM ROUTE.
     *
     * MEASURED 2026-08-06, 0.61 and 0.63, cold boot, GUEST LOST both times.
     * Disassembled from the shipped binary rather than guessed:
     *
     *   ELR  = module + 0x12118  -> HwRead32's volatile load
     *   x30  = module + 0x1DA7C  -> AppleBcmWifiHardware.c:529, the
     *                               HwRead32(Context->Bar0, page + index)
     *                               inside TcmBackplaneCopyOut
     *   x1   = page + index = 0   ESR 0x92000010 EC 0x24, FAR = BAR0 + 0
     *
     * So the fault is an ordinary TCM READ through the BAR0 window, at a
     * backplane address whose page offset computed to zero. Not the literal
     * offset-0 read 0.63 deleted -- a computed one, which is why a contract
     * keyed on the literal could never have caught it.
     *
     * WHY IT ABORTS, AND IT IS THIS FILE'S OWN DOCTRINE. The comment above
     * the TCM accessors (AppleBcmWifiHardware.c) states it exactly:
     *
     *   "THERE ARE TWO GATES, AND THE PLANNER IS ONLY THE FIRST. The planner
     *    decides everything decidable by arithmetic against the length
     *    Windows granted. The second gate is the one the arithmetic cannot
     *    reach: has anything that CANNOT FAULT shown that the endpoint
     *    actually decodes this address?"
     *
     * TcmBackplaneChunk() runs the planner and refuses on IRQL and on the
     * latched-window invariant. It has NO SECOND GATE. So the backplane route
     * reaches the SAME unbacked SRAM that made BAR2 fatal on contact, through
     * a different aperture, licensed by arithmetic alone. It did not avoid
     * the abort; it RELOCATED it.
     *
     * THE PROOF THAT CANNOT FAULT. A PCIe memory WRITE is posted -- no
     * completion, so no abort at the CPU. A READ is non-posted: an
     * Unsupported Request completion becomes an external abort. And PCI
     * config space is root-complex terminated, so reading it cannot abort
     * whatever the endpoint is doing. That gives a sequence with no faulting
     * step:
     *
     *   1. read cfg 0x04 (Command/Status)          -- cannot fault
     *   2. W1C the Status error bits, READ BACK to confirm they cleared
     *   3. issue the POSTED write to the probe address
     *   4. read cfg 0x04 again                     -- cannot fault
     *   5. any error bit latched -> the endpoint did not accept it -> REFUSE
     *   6. only now is a read-back safe; take it and compare
     *
     * Step 2 and step 6 both exist because a write returning success does not
     * mean the register accepted it -- measured freshly on USB4 the same day,
     * where a config write returned success and the register silently read
     * back its original value.
     *
     * WHERE IT PROBES. RamBase + RamSize - 4, the shared-info word. The
     * driver already zeroes that word deliberately during download, so
     * writing it is non-destructive BY DESIGN -- it is the one location in
     * TCM this driver owns outright. The proof is taken ONCE and cached: after
     * the firmware publishes, that word holds the shared-info pointer and must
     * never be clobbered.
     *
     * WHAT IS GATED. READS ONLY. Posted writes cannot abort, so the image
     * copy-in is left alone; it is TcmBackplaneCopyOut that faults and
     * TcmBackplaneCopyOut that refuses. Every caller already handles a FALSE
     * return -- the post-release sampler skips the slot, the read-back
     * verifier reports a mismatch -- so failing closed costs a code-10
     * devnode where the alternative costs the machine and a six-minute
     * recovery.
     *
     * EVERY VALUE HERE HAS A COMPANION SAMPLED BIT. tcm_backplane_gate_sampled
     * says which words were genuinely taken, so a status of zero is never
     * confusable with a status that was never read -- the rule this driver has
     * now paid for twelve times.
     */
    uint32_t tcm_backplane_gate_state;
    uint32_t tcm_backplane_gate_status_pre;
    uint32_t tcm_backplane_gate_status_post;
    uint32_t tcm_backplane_gate_address;
    uint32_t tcm_backplane_gate_written;
    uint32_t tcm_backplane_gate_readback;
    uint32_t tcm_backplane_gate_refusals;
    uint32_t tcm_backplane_gate_sampled;

    /* ---- Appended in version 42 (2026-08-06). ----
     *
     * THE PROBE HAS TWO ENDS, BECAUSE ONE ADDRESS CANNOT PROVE AN APERTURE.
     *
     * v41's gate probed a single word and reported PROVEN. That is necessary
     * and not sufficient, and we already had the counter-evidence in hand:
     * MEASURED 2026-08-06 in m1n1 (0.41), the aperture is live from RamBase
     * (0x200000) UPWARD and dead below it EVEN WHEN FULLY OPEN. The endpoint
     * demonstrably backs some addresses and not others, so a point proof
     * cannot generalise across the range the driver reads.
     *
     * Two captures of the same bugcheck made the same point from the other
     * direction: x1 = 0 on one, x1 = 0xffc on another -- same function, same
     * caller, same abort, different offset. "pageOffset computes to 0"
     * described the sample, not the defect. The aborting thing is a RANGE.
     *
     * So the gate now probes BOTH ENDS of the range the driver actually uses
     * -- RamBase and RamBase + RamSize - 4 -- and PROVEN requires both.
     *
     * AND IT MOVED EARLIER, to download entry BEFORE the image copy. At the
     * first CopyOut (the read-back verification) RamBase already holds the
     * image entry vector, so a posted write there would corrupt the very
     * thing the read-back exists to check. Before CopyIn, TCM contents are
     * don't-care and both ends are non-destructive. The lazy call from
     * CopyOut survives as a backstop for any read that somehow precedes the
     * download.
     *
     * Each end records its own address, its own post-probe status and its own
     * read-back, so a later abort still shows exactly what was proven and
     * where. That property is what kept the one-address gate honest rather
     * than phantom, and it scales with the probe rather than being diluted by
     * it.
     */
    uint32_t tcm_backplane_gate_address_hi;
    uint32_t tcm_backplane_gate_status_post_hi;
    uint32_t tcm_backplane_gate_readback_hi;
    uint32_t tcm_backplane_gate_ends_proven;

    /* ---- Appended in version 43 (2026-08-06). ----
     *
     * THE DOWNLOAD-ENTRY LADDER: the last large blind window in the driver.
     *
     * MEASURED 2026-08-06, 0.65, generations 93 and 172, identical
     * signature: publish_count 11, publish_last_site 16 (DOWNLOAD_ENTRY --
     * the flush at the END of the download preamble, after the pre-copy
     * re-edge), download_step 0, and no 12th publish ever.
     * AppleBcmWifiHwDownloadFirmware() passed its whole preamble and then
     * neither returned nor published again. The devnode reads OK throughout
     * because the download runs on a WDF work item; CM_PROB_NONE cannot
     * reflect anything that happens here.
     *
     * WHAT THE RECORD COULD NOT SAY. Between that flush and the next publish
     * (download_step IMAGE_COPIED) sit: the two-ended backplane gate --
     * config reads, a window move, a POSTED write and a READ-BACK per end --
     * and the whole 2 270 871-byte windowed image copy. The gate stamps
     * tcm_backplane_gate_state in MEMORY as it goes, but nothing publishes
     * in that span, so a stall anywhere inside it leaves a record that still
     * shows the preamble flush. That is exactly what gens 93 and 172 show --
     * and why gate_state 0 in those records is NOT evidence the gate never
     * ran. It was read as exactly that once. The record is a snapshot at
     * publish time; in-memory stamps after the last publish do not exist to
     * a reader.
     *
     * THE FABRIC ASYMMETRY THE FLUSH POLICY IS SHAPED BY (the doctrine above
     * AppleBcmWifiHwSweepBackplaneTcm, measured 2026-08-01): a READ the chip
     * does not answer is a synchronous external abort -- the guest can die,
     * so the rung stamped immediately before each gate read-back is
     * published WITH a flush. A WRITE the chip does not answer is posted: it
     * fails to retire, the issuing CPU wedges, and the rest of the guest
     * limps on -- a registry assign made before it is then still readable
     * over SSH, no flush required. So: rungs that precede only writes
     * publish; rungs that precede a read publish and flush.
     *
     * download_entry_step is the rung. Zero is NOT_ENTERED, and rung 1 is
     * stamped immediately after the argument check, so zero is never
     * ambiguous. COPY_PROGRESS recurs BY DESIGN -- once per 256 KiB
     * milestone of any single backplane copy-in that is large enough to
     * matter (the image; the trailer too if it crosses the threshold), with
     * tcm_backplane_bytes_written saying how far. Every other rung is
     * stamped once, in order, when its step has COMPLETED -- except the two
     * *_ARMED rungs, which mean "the very next device access is the
     * read-back at the recorded end".
     *
     * download_entry_gate_page is the BAR0 page offset the pending gate
     * probe touches -- the exact value HwWrite32/HwRead32 are given. Zero is
     * a LEGAL page offset (both bugcheck captures had page + index == 0), so
     * its companion is the ladder itself: a rung at or past
     * GATE_LOW_WINDOWED means this field was genuinely stamped this start.
     */
    uint32_t download_entry_step;
    uint32_t download_entry_gate_page;
    /* Explicit tail padding, the same rule as reserved1..41: with it the
     * struct's 8-byte size multiple is by construction, not by compiler
     * charity. */
    uint32_t reserved42;
    uint32_t reserved43;

    /* ---- Appended in version 44 (2026-08-06). ----
     *
     * THE SEED, IN FULL. THE LAST HOST-SIDE INPUT THAT WAS NEVER RECORDED.
     *
     * MEASURED (the v39 note above): five cold boots fully diffed, ~380
     * fields, and EXACTLY ONE non-outcome field separated the two signed-boot
     * successes from the three failures -- the poll count. Power domain, CA7
     * wrapper, seed STATUS, boot path, image read-back: byte-identical. The
     * host-visible record is exhausted as a discriminator, and the one input
     * that genuinely differs on every boot -- the 0x100-byte random seed the
     * signed bootloader mixes into its PRNG -- was represented here only by
     * BCryptGenRandom's NTSTATUS. Success 2-in-7 with a fresh random seed
     * each time is exactly the shape a content-dependent acceptance would
     * produce, and nothing on file could test that.
     *
     * Recorded IN FULL, not as a hash: a hash can only say "different every
     * boot", which is already known. The full bytes allow (a) any content
     * property to be tested offline against outcomes, and (b) the decisive
     * experiment -- REPLAY. FwSeedOverride (REG_BINARY, exactly 0x100 bytes,
     * service Parameters key) substitutes the recorded seed of a previous
     * boot; if the outcome follows the seed, the mechanism is confirmed in
     * two boots with no rebuild. That is the HostReadyForce pattern: the
     * hypothesis gets tested in the same boot cycle rather than costing a
     * build, and the record says the value was forced so it can never be
     * read as an organic measurement.
     *
     * HONESTY RULES. BCryptGenRandom runs and stamps its status on EVERY
     * boot, forced or not, so firmware_seed_status stays a real measurement;
     * a valid override then REPLACES the bytes and sets FORCED. The words
     * here are copied from the exact buffer handed to the trailer builder --
     * after any override -- so they are what reached TCM, not what the RNG
     * produced. RECORDED is the companion bit: without it, 256 bytes of
     * zeros would read as a (wildly improbable but not impossible) seed.
     *
     * SECURITY: these bytes seed the firmware's PRNG and land in the
     * registry in the clear. On this bring-up machine that exposure IS the
     * instrument. A production build retires this field and the override
     * together.
     */
    uint32_t firmware_seed_state;
    uint32_t reserved44;
    uint32_t firmware_seed_words[64];

    /* ---- Appended in version 45 (2026-08-08). ----
     *
     * RECEIPTS FOR THE 0.68.0.0 FIXES. Three corrected decisions -- the
     * attach watchdog reset, the DAR-selected H2D doorbell registers, and
     * the host_cap/host_cap2 write -- each get a companion *_state word so
     * a record can say which branch actually ran and how far it got. Zero
     * in a *_state field is "control flow never reached the decision",
     * which is distinct from every bit below; the raw-value fields
     * (watchdog_ssreset_mask, watchdog_intstatus_pre/post,
     * watchdog_mailboxint, mailbox_h2d_mb0/1, host_cap_value) are only
     * meaningful when their companion state bit says they were stamped --
     * the "not taken" rule that the v39 five-boot diff paid for.
     *
     * watchdog_reset_state: the FIX1 receipt
     * (AppleBcmWifiHwWatchdogReset). The old code took the rev<65 branch
     * -- a bare watchdog=4 that clears the CC_WD_ENABLE_MASK nibble and
     * so resets NOTHING on this rev-75 ChipCommon -- and the record could
     * not say so. Now the branch, the programmed scope mask, both
     * intstatus samples around the W1C ack, and the post-reset MAILBOXINT
     * read/ack are all stamped in program order.
     *
     * mailbox_select_state: the FIX3/FIX4 receipt. Which H2D doorbell
     * pair the DAR flag selected (the registers themselves are in
     * mailbox_h2d_mb0/1) and which mailbox-data transport the firmware
     * negotiated (control ring 0x23/0x24 vs TCM words + SBMBX).
     *
     * host_cap_state: the FIX2 receipt. For shared version >= 6 the value
     * written is in host_cap_value; SKIPPED_VERSION records the v5 "the
     * reference never writes it" path as a decision, not a gap.
     */
    uint32_t watchdog_reset_state;
    uint32_t watchdog_ssreset_mask;
    uint32_t watchdog_intstatus_pre;
    uint32_t watchdog_intstatus_post;
    uint32_t watchdog_mailboxint;
    uint32_t mailbox_select_state;
    uint32_t mailbox_h2d_mb0;
    uint32_t mailbox_h2d_mb1;
    uint32_t host_cap_state;
    uint32_t host_cap_value;

    /* ---- Appended in version 46 (2026-08-08). ----
     *
     * THE WARM-RESTART RECEIPT. A warm devnode restart (pnputil
     * /restart-device; KMDF ReleaseHardware -> PrepareHardware with no
     * power cycle) must land the next start on a device the attach SSRESET
     * can reset from a KNOWN state. Two halves, both of which were
     * previously invisible:
     *
     * ATTACH SIDE. attach_kind says whether THIS start is the device
     * object's first attach or a re-attach after a prior ReleaseHardware /
     * PnP retry on the SAME device object. It deliberately claims nothing
     * about machine warmth across a devnode remove -- the context dies with
     * the device object; cross-instance warmth is what start_uptime_100ns
     * (the v31 cold-vs-warm receipt) already answers.
     * attach_ssreset_count counts attach-slot watchdog resets that ran to
     * completion on this instance, so "the warm re-attach re-ran the
     * SSRESET" is a value (>= 2 after one restart cycle), never an
     * inference from logs.
     *
     * RELEASE SIDE. 0.68's teardown left the WLAN firmware RUNNING -- CA7
     * released, rings armed -- and then handed the DART arena back, so a
     * still-mastering function 0 could fault against retracted SID-1
     * mappings until the next attach reset. brcmf_pcie_remove()
     * (pcie.c:2947-2989) and the .reset bus op brcmf_pcie_reset()
     * (pcie.c:1704-1736) both end teardown with brcmf_pcie_reset_device()
     * -- the SAME rev>=65 F0-scoped SSRESET the attach path runs -- so the
     * device is left quiesced, not merely abandoned. 0.69 does the same,
     * BEFORE the DART handback, and these fields receipt it. The release
     * run stamps its OWN receipt words (release_watchdog_*) so it can never
     * overwrite the attach-time record a post-mortem reads first.
     * release_quiesce_status is the NTSTATUS of the release-slot reset;
     * only meaningful when release_quiesce_state carries RESET_RAN or
     * RESET_FAILED.
     */
    uint32_t attach_kind;
    uint32_t attach_ssreset_count;
    uint32_t release_quiesce_state;
    int32_t release_quiesce_status;
    uint32_t release_watchdog_state;
    uint32_t release_watchdog_ssreset_mask;
    uint32_t release_watchdog_intstatus_pre;
    uint32_t release_watchdog_intstatus_post;
    uint32_t release_watchdog_mailboxint;
    /* Explicit tail padding, same rule as reserved42/43: the 8-byte size
     * multiple is by construction, not compiler charity. */
    uint32_t reserved46;

    /* ---- Appended in version 47 (2026-08-13). ----
     *
     * THE GET_VERSION CONTROL-PATH RECEIPTS. Gen 196 (0.68) reached the
     * deepest state ever measured -- firmware up, shared v7 parsed, host_cap
     * 0x1407 written, legacy doorbells selected, host-ready 0xf, datapath
     * COMPLETE -- and stopped at stage 13 with STATUS_IO_TIMEOUT, a record
     * that could not separate its four candidate causes. Every question that
     * timeout raises is now a FIELD:
     *
     * RESPONSE BUFFERS. ioctlresp_posted is how many of the 8-deep
     * IOCTL-response pool (msgbuf.c:85) actually landed on the control ring
     * at datapath start; ioctlresp_reposted counts post-completion refills
     * (msgbuf.c:909-911). 0.68 posted ONE response buffer and it aliased
     * the request buffer; 8/0 on a failing boot now means "the pool was
     * armed and nothing ever consumed it".
     *
     * COMPLETION MATCHING. ioctl_trans_id_sent vs ioctl_cmplt_last_trans_id
     * (stamped for EVERY IOCTL_CMPLT drained, matched or not), with
     * ioctl_cmplt_seen / ioctl_cmplt_mismatches counting them, so "the
     * firmware answered under a different id" stops being invisible.
     * ioctl_cmplt_last_status is the firmware's own status word from that
     * last completion.
     *
     * THE CONTROL-COMPLETE RING ITSELF. d2h_ctl_msgs_drained counts every
     * message the drain consumed from that ring, whatever its type;
     * d2h_ctl_last_msgtype names the newest one. Zero drained with
     * d2h_ctl_dev_widx_at_timeout moved = host drain fault; both zero =
     * the firmware produced nothing.
     *
     * DEEP SLEEP (mb_via_ctl, the negotiated transport). d2h_mbdata_seen /
     * d2h_mbdata_last record every D2H mailbox word (0x24 messages or the
     * TCM dtoh word); h2d_mbdata_sent / h2d_mbdata_last / h2d_mbdata_refused
     * record our side (DS_ACK 0x2 travels here as a 0x23 message,
     * pcie.c:925-935, msgbuf.c:1522-1550). All zero = no DS traffic at all,
     * which retires the "slept through the doorbell after an unacked DS
     * request" variant.
     *
     * THE CONTROL DOORBELL. ctl_doorbell_address / ctl_doorbell_value,
     * stamped only on the control-submit tail -- the v34 doorbell pair is
     * overwritten by all 256+ RX-post doorbells and so describes the LAST
     * bell, not the one GET_VERSION depended on.
     *
     * THE TIMEOUT SNAPSHOT. getver_timeout_state receipts the two bare
     * device-owned indices read back at expiry:
     * h2d_ctl_dev_ridx_at_timeout (did the firmware CONSUME the submits?)
     * and d2h_ctl_dev_widx_at_timeout (did it PRODUCE anything?). 0/0 with
     * both _OK bits and 10+ submits outstanding indicts the submit-side
     * transport -- and the one submit-side divergence left after the 0.70
     * audit is TCM ring indices on a firmware that advertises
     * BRCMF_PCIE_SHARED_DMA_INDEX (flags bit16, measured 0x78010007): the
     * reference on this firmware runs host-memory indices and takes TCM
     * only as a malloc-failure fallback (pcie.c:1412-1430).
     */
    uint32_t ioctlresp_posted;
    uint32_t ioctlresp_reposted;
    uint32_t ioctl_trans_id_sent;
    uint32_t ioctl_cmplt_seen;
    uint32_t ioctl_cmplt_last_trans_id;
    uint32_t ioctl_cmplt_last_status;
    uint32_t ioctl_cmplt_mismatches;
    uint32_t d2h_ctl_msgs_drained;
    uint32_t d2h_ctl_last_msgtype;
    uint32_t d2h_mbdata_seen;
    uint32_t d2h_mbdata_last;
    uint32_t h2d_mbdata_sent;
    uint32_t h2d_mbdata_last;
    uint32_t h2d_mbdata_refused;
    uint32_t ctl_doorbell_address;
    uint32_t ctl_doorbell_value;
    uint32_t getver_timeout_state;
    uint32_t d2h_ctl_dev_widx_at_timeout;
    uint32_t h2d_ctl_dev_ridx_at_timeout;
    /* Explicit tail padding, same rule as reserved46. */
    uint32_t reserved47;

    /* ---- Appended in version 48 (2026-08-13). ----
     *
     * THE DMA-INDEX RECEIPTS. The v47 record (every start gen 209-216)
     * closed the stage-13 case: firmware up, flags 0x78010007 -- bit16
     * BRCMF_PCIE_SHARED_DMA_INDEX SET, bit20 SHARED_DMA_2B_IDX clear --
     * GET_VERSION submitted, doorbell 0x140 rung, and the firmware consumed
     * NOTHING (h2d_ctl_dev_ridx 0 WITH its _OK receipt). On that flag the
     * reference runs HOST-MEMORY ring indices, TCM only as a malloc-failure
     * fallback (pcie.c:1412-1470, 1802-1807); this driver ran TCM
     * unconditionally, so the firmware fetched its indices from host
     * addresses nobody had programmed. 0.71 implements the DMA-index mode;
     * this block makes the mode, the programming and both ends of the
     * GET_VERSION window measurable:
     *
     * dma_idx_state    which mode ran and why (MODE_TCM / MODE_DMA, the two
     *                  fallback causes), whether the four ringinfo hostaddr
     *                  fields were programmed, and one receipt per sampled
     *                  index below. Zero = a pre-v48 record or a start that
     *                  never reached AppleBcmWifiHwInitRings().
     * dma_idx_sz       the EFFECTIVE per-slot size: 0 in TCM mode, else 2/4
     *                  (this firmware: 4).
     * dma_idx_*_iova_lo/hi  the four array addresses programmed into the
     *                  ringinfo hostaddr fields (h2d_w/h2d_r/d2h_w/d2h_r,
     *                  ringinfo bytes 20/28/36/44) -- what the firmware was
     *                  TOLD, so a DART fault log can be matched against it.
     * dma_idx_*_submit the control-ring triple LATCHED at the first IOCTL
     *                  submit (GET_VERSION): the H2D write index this host
     *                  published, the D2H read index it published, and the
     *                  device-owned D2H write index.
     * dma_idx_*_timeout the same triple at IOCTL-timeout expiry. submit
     *                  h2d_w=1 with timeout d2h_w moved = the firmware SAW
     *                  the submit -- the exact question v47 could only
     *                  answer for the mode that was wrong.
     */
    uint32_t dma_idx_state;
    uint32_t dma_idx_sz;
    uint32_t dma_idx_h2d_w_iova_lo;
    uint32_t dma_idx_h2d_w_iova_hi;
    uint32_t dma_idx_h2d_r_iova_lo;
    uint32_t dma_idx_h2d_r_iova_hi;
    uint32_t dma_idx_d2h_w_iova_lo;
    uint32_t dma_idx_d2h_w_iova_hi;
    uint32_t dma_idx_d2h_r_iova_lo;
    uint32_t dma_idx_d2h_r_iova_hi;
    uint32_t dma_idx_h2d_ctl_widx_submit;
    uint32_t dma_idx_d2h_ctl_ridx_submit;
    uint32_t dma_idx_d2h_ctl_widx_submit;
    uint32_t dma_idx_h2d_ctl_widx_timeout;
    uint32_t dma_idx_d2h_ctl_ridx_timeout;
    uint32_t dma_idx_d2h_ctl_widx_timeout;

    /* ---- Appended in version 49 (2026-08-13). ----
     *
     * THE DOWNLOAD ROUTE AND THE START'S OWN VERDICT.
     *
     * The boot-time stall: the ~2.27 MB image plus the trailer and the
     * ~700 KiB clear went to TCM as ~750k individual 32-bit stores through
     * the 4 KiB BAR0 backplane window -- each store a WRITE_REGISTER_ULONG
     * with its own barrier, plus a config-space window move (a KMDF
     * SetBusData/GetBusData round trip) every 4 KiB. Many seconds, all of it
     * inside the PnP start path. 0.72 replaces the copy-IN with a direct
     * BAR2 bulk posted-write copy (brcmfmac's own shape: memcpy_toio()
     * straight over the ioremapped BAR2 at rambase, pcie.c:2064-2065),
     * bounded by the same pure planner as every other TCM access and taken
     * only when this boot has proven it safe. Writes are POSTED: an
     * undecoded target drops them and latches PCI Status, it cannot fault
     * the CPU -- so the copy needs no read gate; every READ keeps the
     * two-ended decode gate exactly as before.
     *
     * download_route         which mechanism carried the download's writes
     *                        (enum below). Zero = pre-v49 record or a start
     *                        that never reached the route decision.
     * download_route_detail  WHY, bit by bit: the knob, the mapped BAR2, the
     *                        sys_mem edge, the two-ended gate verdict, and
     *                        the one-word BAR2 decode probe's receipts
     *                        (posted write -> config Status -> read-back
     *                        through the ALREADY-LICENSED window: no
     *                        faultable step anywhere).
     * download_bytes         bytes pushed to TCM during the download,
     *                        whichever route carried them.
     * download_direct_bytes  the subset that went through the direct BAR2
     *                        bulk path; download_bytes minus this is what
     *                        fell back to the windowed route.
     * download_duration_ms   wall time spent inside the TCM write
     *                        primitives during the download
     *                        (KeQueryPerformanceCounter around each bulk
     *                        write, summed). The before/after comparison
     *                        this field exists for: windowed ~seconds,
     *                        direct ~tens of milliseconds.
     * start_disposition      the HARDWARE layer's verdict on how far this
     *                        start got (enum below) -- stamped at the
     *                        decisive exits so the record names the stage
     *                        the devnode actually ended on even if a layer
     *                        above misreports it as OK.
     * start_disposition_status  the NTSTATUS of that verdict.
     * getver_fail_action     receipt for the honest-failure action on a
     *                        GET_VERSION verdict: RECORDED is stamped on
     *                        every failure, MARKED_FAILED only after
     *                        WdfDeviceSetFailed() was actually called, so
     *                        "the devnode should not read OK" is a measured
     *                        claim, never an assumed one.
     */
    uint32_t download_route;
    uint32_t download_route_detail;
    uint32_t download_bytes;
    uint32_t download_direct_bytes;
    uint32_t download_duration_ms;
    uint32_t start_disposition;
    int32_t start_disposition_status;
    uint32_t getver_fail_action;

    /* ---- Appended in version 50 (2026-08-14). ----
     *
     * THE WiFiCx EXPOSURE BLOCK. 0.71 proved the transport answers and 0.73
     * built the versioned fwil builders, and the driver STILL presented no
     * Wi-Fi interface -- and nothing in the record could say which of the
     * steps between "transport alive" and "WlanSvc shows a network list"
     * was the one that never ran. This block makes each one a receipt.
     *
     * proto_negotiate_state  APPLE_BCM_WIFI_PROTO_NEG_* flags: which of the
     *                        one-time interface-version queries
     *                        (feature.c:340-408 in the Asahi brcmfmac
     *                        reference) ran, answered, and what rule picked
     *                        the stored value. Zero = pre-v50 record or a
     *                        start that never reached negotiation
     *                        (synthetic transport included).
     * proto_join_version     the stored "join" struct version. Valid only
     *                        with ATTEMPTED set; the builders refuse > 1 at
     *                        use rather than guessing a layout
     *                        (join_param.c:264-288 refuses the same way).
     * proto_scan_version     the stored scan-params version (1 or 2 usable;
     *                        scan_param.c:421-444 also names 3/4, which
     *                        ScanCore deliberately refuses).
     * proto_wlc_version      "wlc_ver" reply: major << 16 | minor. Valid
     *                        only with WLC_VER_OK set.
     * join_fallback_taken    how many times the version-rejected "join"
     *                        iovar fell back to direct BRCMF_C_SET_SSID
     *                        (cfg80211.c:2320-2360 falls back on ANY join
     *                        error).
     * join_fallback_status   NTSTATUS of the most recent fallback SET_SSID.
     * event_mask_form        which "event_msgs" framing was written (enum
     *                        below): the probe's answer made real.
     * event_mask_status      NTSTATUS of that write.
     * adapter_state          how far adapter exposure got (enum below):
     *                        WiFiCx never asked / refused not-ready / MAC
     *                        query failed / NetAdapter create-start failed /
     *                        created. "Never asked" with everything else
     *                        healthy points at WiFiCx itself -- most
     *                        plausibly missing capability publication.
     * adapter_exposure_status  NTSTATUS of the adapter path's failing (or
     *                        final) step. (adapter_status, the v1 field the
     *                        ADAPTER_CREATED stage stamps, keeps its name
     *                        and its meaning.)
     * chanspecs_status       NTSTATUS of the "chanspecs" iovar GET
     *                        (cfg80211.c:6985-6987) -- the measured channel
     *                        list every published band entry derives from.
     * chanspec_total         the count the firmware's reply claimed.
     * chanspec_2g/5g/6g      distinct 20 MHz control channels DECODED per
     *                        band under the GET_VERSION io type; what the
     *                        band capabilities actually published.
     * phy_probe_state        APPLE_BCM_WIFI_PHY_PROBE_* flags for the
     *                        nmode/vhtmode/he/rxchain/txchain queries
     *                        (cfg80211.c:7494-7523) -- OK bit = the iovar
     *                        answered; ON bit = it answered non-zero.
     * bands_published        WIFI_BAND_INFO entries handed to
     *                        WifiDeviceSetBandCapabilities (0 = nothing
     *                        published -- the fail-closed outcome).
     * phys_published         WIFI_PHY_INFO entries handed to
     *                        WifiDeviceSetPhyCapabilities.
     * band_caps_status       NTSTATUS of WifiDeviceSetBandCapabilities;
     *                        STATUS_DEVICE_NOT_READY sentinel = never
     *                        called.
     * phy_caps_status        NTSTATUS of WifiDeviceSetPhyCapabilities;
     *                        same sentinel convention.
     * device_caps_status     NTSTATUS of WifiDeviceSetDeviceCapabilities at
     *                        WDI init.
     * station_caps_status    NTSTATUS of WifiDeviceSetStationCapabilities
     *                        at WDI init.
     */
    uint32_t proto_negotiate_state;
    uint32_t proto_join_version;
    uint32_t proto_scan_version;
    uint32_t proto_wlc_version;
    uint32_t join_fallback_taken;
    int32_t join_fallback_status;
    uint32_t event_mask_form;
    int32_t event_mask_status;
    uint32_t adapter_state;
    int32_t adapter_exposure_status;
    int32_t chanspecs_status;
    uint32_t chanspec_total;
    uint32_t chanspec_2g;
    uint32_t chanspec_5g;
    uint32_t chanspec_6g;
    uint32_t phy_probe_state;
    uint32_t bands_published;
    uint32_t phys_published;
    int32_t band_caps_status;
    int32_t phy_caps_status;
    int32_t device_caps_status;
    int32_t station_caps_status;
    /*
     * Version 51 (2026-08-14): CLM regulatory-blob download receipts. The
     * BCM4388 firmware carries NO built-in regulatory table -- tokara.clmb IS
     * the regulatory database -- so until it is pushed to the chip via the
     * "clmload" iovar the "chanspecs" list comes back empty (SUCCESS, count 0)
     * and WlanSvc surfaces no Wi-Fi interface. These record whether that
     * download ran and how the firmware received it.
     */
    int32_t clm_status;     /* NTSTATUS of AppleBcmWifiHwDownloadClm; sentinel
                             * STATUS_DEVICE_NOT_READY = never attempted */
    uint32_t clm_bytes;     /* CLM bytes pushed; valid iff clm_status != sentinel */
    uint32_t clm_fw_status; /* firmware "clmload_status" read-back; valid iff
                             * clm_status != sentinel */
    /*
     * Version 52 (2026-08-14): WDI command trace. WiFiCx drives the adapter's
     * post-NetAdapterStart bring-up as a serialized WDI command sequence; a
     * required command refused with STATUS_NOT_SUPPORTED stalls it, so the
     * interface never becomes operational and WlanSvc never enumerates it.
     * These record how far that sequence got and what (if anything) was refused.
     */
    uint32_t wdi_commands_seen;
    uint32_t wdi_commands_refused;
    uint32_t wdi_last_refused_message_id;
    uint32_t wdi_indications_sent;
    uint16_t wdi_ledger[16]; /* first 16 WDI message ids WiFiCx sent, in order */
    /*
     * Version 53 (2026-08-14): datapath-queue discriminator. WiFiCx creates the
     * TX/RX packet queues while bringing the adapter operational after
     * SET_ADAPTER_CONFIGURATION; whether that step fires distinguishes an
     * adapter-init failure (queues never created) from a later state-machine
     * wedge (queues created). Counts the create-callback invocations;
     * adapter_start_status is the NetAdapterStart NTSTATUS.
     */
    uint32_t tx_queue_created;
    uint32_t rx_queue_created;
    int32_t adapter_start_status;
    /*
     * Version 54 (2026-08-14): event-mask activation receipts. A fixed-length
     * event_msgs SET was rejected (0xC000009C) in both framings; the driver now
     * GETs the firmware's own mask, ORs its events in, and writes it back at the
     * firmware's reported length (read-modify-write, as brcmfmac does).
     */
    uint32_t event_mask_get_len;   /* firmware's event_msgs mask length, bytes */
    int32_t event_mask_get_status; /* NTSTATUS of that GET */
    /*
     * Version 55 (2026-08-14): the RAW firmware bcmerror (hw->IoctlStatus) for
     * each event-activation ioctl, and which framing finally took. 0.84/0.85
     * saw NTSTATUS 0xC000009C (STATUS_DEVICE_DATA_ERROR) collapse every distinct
     * firmware rejection -- BADLEN vs BADARG vs UNSUPPORTED -- into one code, and
     * 0.85 additionally passed the WRONG mask length (64, not the wcc
     * DIV_ROUND_UP(BRCMF_WCC_E_LAST=213,8)=27). These name the firmware's own
     * complaint so a persisting failure is attributable in one boot instead of
     * guessed. event_path: 0=neither took, 1=plain event_msgs, 2=event_msgs_ext.
     */
    uint32_t event_get_fw_status;  /* firmware bcmerror of the plain GET */
    uint32_t event_set_fw_status;  /* firmware bcmerror of the plain SET */
    uint32_t event_ext_fw_status;  /* firmware bcmerror of the ext SET fallback */
    uint32_t event_path;           /* which framing succeeded (see above) */
    /*
     * Version 56 (2026-08-14): raw scan BSS capture -- DIAGNOSTIC. Scans list
     * networks but every name is blank: the fixed bss_info SSID field read 0 and
     * the IE blob led with an EMPTY SSID element followed by ~10 bytes before a
     * real SSID element, so neither the fixed-field synthesis nor the blob gives
     * Windows a name. This captures the first 192 bytes of the most recently
     * parsed bss_info verbatim, plus the three values the parser derived from it,
     * so the true on-wire layout (bss_info version, real ie_offset) can be read
     * off one boot instead of guessed. May be retired once the layout is pinned.
     */
    uint32_t scan_bss_ssid_len;      /* parser's Bss[18] SSID_len         */
    uint32_t scan_bss_ie_offset;     /* parser's ie_offset (Bss+116)      */
    uint32_t scan_bss_ie_length;     /* parser's ie_length (Bss+120)      */
    uint32_t scan_bss_record_length; /* parser's length field (Bss+4)     */
    uint8_t  scan_bss_raw[192];      /* first 192 bytes of the bss_info    */
    /*
     * Version 57 (2026-08-14): the BUILT beacon frame for a NAMED record
     * (ssid_length > 0), captured right after AppleBcmWifiBuildBeaconFrame.
     * The parse is proven correct (a named record reads ssid_len>0 with clean
     * IEs), yet Windows still shows blank names -- so this shows exactly what
     * frame the driver hands WlanSvc: whether the synthesized SSID element is
     * at +36 and the frame is well-formed. scan_bss_raw/ssid_len above now also
     * hold that same NAMED record (capture switched from nameless to named), so
     * the two correspond.
     */
    uint32_t built_beacon_len;       /* AppleBcmWifiBuildBeaconFrame return */
    uint8_t  built_beacon_raw[68];   /* first 68 bytes of the built frame   */
    /*
     * Version 58 (2026-08-14): connect-path firmware-event trace. With MFP+BIP
     * advertised, WlanSvc's candidate matcher now passes and WDI_TASK_CONNECT
     * reaches the driver, but the connect completes with failure ("network not
     * available", RSSI 255). AppleBcmWifiWdiCompleteConnect(Success) is driven
     * purely by firmware events (LINK-up => TRUE; SET_SSID-fail / DEAUTH /
     * DISASSOC => FALSE). This ring captures the most recent firmware events so
     * we can see EXACTLY which event and status/reason ended the association.
     * conn_evt_head is the next write slot (mod 6); each slot is
     * [event_code, status, reason, flags].
     */
    uint32_t conn_evt_head;          /* next write slot into conn_evt_ring   */
    uint32_t conn_evt_count;         /* total firmware events since start    */
    uint32_t conn_evt_ring[6][4];    /* [code,status,reason,flags] per event */
    uint32_t conn_last_security;     /* wdi->ConnectSecurity at last connect */
    uint32_t conn_last_mfp;          /* wdi->ConnectMfp at last connect      */
    /*
     * Version 59 (2026-08-14): EAPOL datapath trace. Association to test AP
     * now succeeds (LINK up), but no WDI_SET_ADD_CIPHER_KEYS ever arrives -- the
     * WPA2 4-way handshake never completes. The prime suspect is the TX flow
     * ring, which is bound to the BROADCAST destination at adapter-create and
     * never rebound to the associated AP, so unicast EAPOL M2/M4 (ethertype
     * 0x888E, DA = AP BSSID) may not reach the AP. This trace answers, without
     * a risky flow-ring change: does the OS hand us EAPOL at all (dp_tx_eapol),
     * to what DA (dp_tx_last_da), and does the AP's M1/M3 come back up the RX
     * path (dp_rx_eapol, dp_rx_last_sa)? ethertype is host-order (0x888E EAPOL).
     */
    uint32_t dp_tx_total;            /* frames handed to AppleBcmWifiHwTransmit */
    uint32_t dp_tx_eapol;            /* of those, ethertype 0x888E              */
    uint32_t dp_tx_last_ethertype;   /* ethertype of the most recent TX frame   */
    uint8_t  dp_tx_last_da[6];       /* DA of the most recent TX frame          */
    uint8_t  dp_tx_pad[2];
    uint32_t dp_rx_total;            /* frames indicated by IndicateReceive     */
    uint32_t dp_rx_eapol;            /* of those, ethertype 0x888E              */
    uint32_t dp_rx_last_ethertype;   /* ethertype of the most recent RX frame   */
    uint8_t  dp_rx_last_sa[6];       /* SA of the most recent RX frame          */
    uint8_t  dp_rx_pad[2];
    /*
     * Version 60 (2026-08-15): WiFiCx peer-registration trace. The EAPOL data
     * path never started after association because the driver never called
     * WifiAdapterAddPeer -- the WiFiCx contract that activates a station port's
     * TX/RX NET queues. The link-up edge now requests an add (deferred to the
     * passive poll timer, since AddPeer is PASSIVE_LEVEL-only) and link-down a
     * remove. A non-zero peer_add_calls after a connect confirms the datapath
     * was activated; if dp_rx counters then advance, staged EAPOL M1 reached the
     * OS. Applied under the same idempotent PeerActive guard the driver uses.
     */
    uint32_t peer_add_calls;         /* WifiAdapterAddPeer calls made            */
    uint32_t peer_remove_calls;      /* WifiAdapterRemovePeer calls made         */
    /*
     * Version 61 (2026-08-15): the link-state / datapath-start trace. Under
     * WiFiCx (26100 ARM64), NDIS_STATUS_LINK_STATE with
     * MediaConnectStateConnected is raised only upon receiving
     * WDI_INDICATION_LINK_STATE_CHANGE -- so a station stays
     * oper-Down/media-Disconnected, transmits nothing and
     * has its RX queue left unserviced until the miniport sends that
     * indication after a successful association. link_state_ind_sent proves
     * we sent it (and link_state_ind_status carries the TLV-generate result
     * when we could not); privacy_exemption_seen counts the accepted
     * WDI_SET_PRIVACY_EXEMPTION_LIST (the connect preamble's EAPOL 0x888E
     * exemption, previously refused in the default arm); the dp_*_advance
     * counters prove the OS actually started polling the NET queues, and
     * dp_rx_delivered counts frames really handed into posted OS buffers --
     * the number that must go non-zero for EAPOL M1 to reach the supplicant.
     */
    uint32_t link_state_ind_sent;    /* LINK_STATE_CHANGE indications sent      */
    int32_t  link_state_ind_status;  /* last generate status (0 = success)      */
    uint32_t privacy_exemption_seen; /* SET_PRIVACY_EXEMPTION_LIST accepted     */
    uint32_t dp_tx_advance_calls;    /* EvtAdvanceTxQueue invocations           */
    uint32_t dp_rx_advance_calls;    /* EvtAdvanceRxQueue invocations           */
    uint32_t dp_rx_delivered;        /* frames copied into OS RX buffers        */
    /*
     * Version 62 (2026-08-15): the real associated channel/band reported in
     * the post-association LINK_STATE_CHANGE per-link info. 0.107 sent
     * placeholder 2.4 GHz/channel 6; these carry the true values taken from
     * the connect task's chosen BSS entry (ChannelInfo). link_info_band is a
     * WDI_BAND_ID (1=2.4, 2=5, 5=6 GHz). A connect to a 5 GHz AP must now
     * read link_info_band=2 with the real channel (e.g. 36); a mismatch
     * against the AP's actual band was a candidate reason the OS abandoned
     * the connection despite a clean association.
     */
    uint32_t link_info_channel;      /* WDI_CHANNEL_NUMBER put in LINK_INFO     */
    uint32_t link_info_band;         /* WDI_BAND_ID put in LINK_INFO            */
    /*
     * Version 63 (2026-08-15): the association-result acceptance trace.
     * WlanSvc was stuck at "associating" (never "authenticating") because
     * WifiCx's 26100 association-success handler (RVA 0x9a7e0) refuses a
     * result whose AssociationRequestFrame is absent/fixed-fields-only, and
     * the model additionally requires WDI_TLV_PHY_TYPE_LIST in every result
     * container (WiFiCxModel.xml:1786). The result now carries a real
     * request-frame body (firmware assoc_req_ies, else the connect task's
     * own IE run), a best-effort response frame, and one active PHY type.
     * assoc_result_gen_status answers "did the TLV generate at all"
     * (previous versions never recorded it -- an empty required PHY list may
     * have failed generation silently); assoc_ies_source: 0 none,
     * 1 firmware iovars, 2 connect-task IEs.
     */
    int32_t  assoc_result_gen_status; /* Generate...AssociationResult status    */
    uint32_t assoc_result_sent;       /* ASSOCIATION_RESULT indications sent    */
    uint32_t assoc_ies_source;        /* 0 none / 1 firmware / 2 connect IEs    */
    int32_t  assoc_ies_fw_status;     /* "assoc_info" iovar NTSTATUS            */
    uint32_t assoc_req_frame_len;     /* request frame body bytes reported      */
    uint32_t assoc_resp_frame_len;    /* response frame body bytes reported     */
    /*
     * Version 64 (2026-08-15): the RAW generated bytes of the
     * WDI_INDICATION_LINK_STATE_CHANGE indication (id 53). The generate SUCCEEDS
     * (link_state_ind_status=0) yet WiFiCx never flips the medium to Connected,
     * even with the indication sent twice (before + after CONNECT_COMPLETE). The
     * prime suspect is WiFiCx's OWN parse of our TLV being stricter than our
     * generator -- so capture the exact wire bytes (WDI_MESSAGE_HEADER + the
     * LINK_STATE_CHANGE params + the one WDI_LINK_INFO container) to diff them
     * field-for-field against WiFiCxModel.xml. link_state_gen_len is the full
     * generated length; link_state_raw holds the first bytes.
     */
    uint32_t link_state_gen_len;      /* GenerateWdiIndicationLinkStateChange len */
    uint8_t  link_state_raw[160];     /* first 160 bytes of the generated TLV     */
    /*
     * Version 65 (2026-08-15): WDI_GET_STATISTICS service trace. The 0.109
     * NWiFi ETW showed QueryAdapterSync repeatedly issuing
     * OID_DOT11_STATISTICS (0x0E020183 -- MANDATORY ExtSTA OID,
     * NWF_DEFINE_OID(0x83, STATISTICS, MANDATORY)), which WiFiCx forwards as
     * WDI_GET_STATISTICS (34); the default-arm refusal (14 per connect, last
     * refused id 34) is why every OS counter surface (Get-NetAdapterStatistics,
     * NWiFi event 10077) rendered zeros and repeatedly faked an "RX dropped"
     * signal during this debugging. Now served with the real datapath
     * counters. Appends at 3020, reclaiming the v64 tail padding.
     */
    uint32_t get_statistics_served;     /* WDI_GET_STATISTICS answered         */
    int32_t  get_statistics_gen_status; /* last stats TLV generate status      */
    /*
     * Version 66 (2026-08-15): the refused-command ring. wdi_last_refused_
     * message_id keeps only the single most recent denial, which hides WHICH
     * commands WiFiCx asked for and we refused across a connect -- the exact
     * question for the media/RX gate (the station never leaves media-
     * Disconnected, and a refused post-association port command is a leading
     * suspect). This 8-deep ring names every refused id so the command WiFiCx
     * needs and we deny is read out directly. wdi_refused_head is the next
     * write slot (mod 8).
     */
    uint32_t wdi_refused_head;          /* next write slot into the ring       */
    uint16_t wdi_refused_ring[8];       /* last 8 refused WDI message ids       */

    /*
     * v67 (0.136): CONNECT-MECHANISM DIAGNOSTICS. Appended at 3048 so every
     * prior offset is unchanged. These exist to pinpoint, without a kernel
     * debugger, why the WiFiCx STA port never reaches operational: the PortId
     * carried by each connect indication (they MUST all equal the connect
     * task's PortId or WiFiCx drops the indication before the port handler),
     * the TransactionIds, the media-set attempts, and a step bitmask of how far
     * the connect flow actually got.
     */
    uint16_t connect_task_portid;        /* 3048: PortId in the WDI_TASK_CONNECT header */
    uint16_t wificx_port_id;             /* 3050: WifiAdapterGetPortId(adapter)         */
    uint16_t assoc_result_portid;        /* 3052: PortId used to send ASSOCIATION_RESULT*/
    uint16_t lsc_portid;                 /* 3054: PortId used to send LINK_STATE_CHANGE */
    uint16_t connect_complete_portid;    /* 3056: PortId used to send CONNECT_COMPLETE  */
    uint16_t wificx_adapter_type;        /* 3058: WifiAdapterGetType(adapter)           */
    uint32_t connect_task_txid;          /* 3060: TransactionId of the connect task     */
    uint32_t connect_complete_txid;      /* 3064: TransactionId used in CONNECT_COMPLETE */
    uint32_t media_set_connected_count;  /* 3068: NetAdapterSetLinkState(Connected) calls */
    uint32_t media_set_disconnected_count;/* 3072: NetAdapterSetLinkState(Disconnected)  */
    uint32_t connect_complete_sent;      /* 3076: CONNECT_COMPLETE M4 indications sent   */
    uint32_t connect_step_mask;          /* 3080: bitmask of connect steps reached       */
    uint32_t reserved_v67;               /* 3084: 8-byte alignment pad                   */

    /*
     * Version 68 (0.139.0.0): DOT11_RESET / SET_ADAPTER_CONFIGURATION per-port
     * MAC handling. One record per DOT11 reset -- overwritten each reset -- so
     * the tester can confirm, without a debugger, whether WiFiCx requested a
     * different station MAC and whether firmware accepted it. The MAC-apply
     * subset (firmware_*_status, firmware_mac_readback, firmware_mac_verified,
     * netadapter_current_mac_applied, port_current_mac, mac_generation,
     * reset_mac_source) is written by the shared apply path, so it also reflects
     * a SET_ADAPTER_CONFIGURATION apply. The connect_* fields stamp the FOLLOWING
     * connect with the same mac_generation and the exact MACs it used, so the
     * invariant "requested reset MAC == firmware readback == Port.CurrentMac ==
     * NetAdapter current == LINK_INFO.LocalLinkMAC" is checkable end to end.
     */
    uint32_t reset_transaction_id;       /* 3088: DOT11_RESET TransactionId              */
    int32_t  reset_parse_status;         /* 3092: NDIS_STATUS of ParseWdiTaskDot11Reset  */
    int32_t  firmware_set_mac_status;    /* 3096: NTSTATUS of the cur_etheraddr SET       */
    int32_t  firmware_get_mac_status;    /* 3100: NTSTATUS of the cur_etheraddr readback  */
    uint32_t mac_generation;             /* 3104: ++ on each successful reset-MAC apply    */
    int32_t  reset_m3_status;            /* 3108: NDIS_STATUS the DOT11_RESET M3 completed */
    int32_t  reset_m4_status;            /* 3112: NDIS_STATUS in DOT11_RESET_COMPLETE (M4) */
    uint16_t reset_port_id;              /* 3116: PortId of the reset                     */
    uint8_t  reset_set_default_mib;      /* 3118: Dot11ResetParameters.SetDefaultMIB       */
    uint8_t  reset_mac_present;          /* 3119: ResetMACAddress optional was present     */
    uint8_t  reset_mac_source;           /* 3120: 0=perm,1=adapter_cfg,2=dot11_reset       */
    uint8_t  firmware_mac_verified;      /* 3121: readback matched the requested MAC       */
    uint8_t  netadapter_current_mac_applied; /* 3122: NetAdapterSetCurrentLinkLayerAddress ran */
    uint8_t  reserved_v68_pad0;          /* 3123: align the trailing MAC byte arrays       */
    uint8_t  reset_requested_mac[6];     /* 3124: ResetMACAddress WiFiCx asked us to set   */
    uint8_t  reset_previous_active_mac[6];/* 3130: Port.CurrentMac before this reset        */
    uint8_t  firmware_mac_before[6];     /* 3136: cur_etheraddr read before the SET        */
    uint8_t  firmware_mac_readback[6];   /* 3142: cur_etheraddr read after the SET         */
    uint8_t  port_current_mac[6];        /* 3148: Port.CurrentMac after the apply           */
    uint8_t  connect_association_local_mac[6]; /* 3154: local MAC in the ASSOCIATION_RESULT */
    uint8_t  connect_link_info_local_mac[6];   /* 3160: LINK_INFO.LocalLinkMAC of the connect */
    uint8_t  connect_firmware_cur_etheraddr[6];/* 3166: cur_etheraddr read on the connect   */
    uint32_t connect_mac_generation;     /* 3172: mac_generation stamped on the connect     */

    /* Version 69 fields are retired and retained only for ABI compatibility. */
    uint32_t mlme_serialize_enabled;       /* 3176: always zero */
    uint32_t mlme_preconnect_drain_enabled;/* 3180: always zero */
    uint32_t mlme_drop_stale_enabled;      /* 3184: always zero */

    uint32_t scan_active_when_connect_arrived; /* 3188: connect found a live scan  */
    uint32_t scan_abort_issued;            /* 3192: firmware escan abort sent      */
    uint32_t scan_abort_terminal_seen;     /* 3196: terminal scan event observed   */
    uint32_t scan_abort_timeout;           /* 3200: waited out the abort bound     */
    uint32_t scan_task_completion_count;   /* 3204: old scan tasks completed once  */

    uint32_t preconnect_cleanup_needed;    /* 3208: firmware was joining/associated*/
    uint32_t preconnect_deauth_issued;     /* 3212: internal deauth/disassoc sent  */
    uint32_t preconnect_link_down_seen;    /* 3216: matching LINK-down observed     */
    uint32_t preconnect_assoc_empty_verified;/* 3220: firmware reported no BSSID    */
    uint32_t preconnect_cleanup_timeout;   /* 3224: waited out the cleanup bound   */

    uint32_t stale_scan_events_dropped;    /* 3228: escan results quarantined       */
    uint32_t stale_link_events_dropped;    /* 3232: LINK events quarantined          */
    uint32_t stale_set_ssid_events_dropped;/* 3236: SET_SSID events quarantined      */
    uint32_t stale_deauth_events_dropped;  /* 3240: DEAUTH/DISASSOC quarantined       */

    uint32_t join_issued_before_scan_quiesced;    /* 3244: MUST STAY 0             */
    uint32_t join_issued_before_cleanup_quiesced; /* 3248: MUST STAY 0             */

    uint32_t connect_epoch;                /* 3252: Epoch stamped on the connect    */
    uint32_t association_event_epoch;      /* 3256: Epoch of the assoc/LINK event   */
    uint32_t connect_complete_epoch;       /* 3260: Epoch at CONNECT_COMPLETE       */

    uint32_t set_ssid_abort_count;         /* 3264: SET_SSID status==ABORT(4) seen  */
    uint32_t link_reason2_count;           /* 3268: LINK-down reason==2 seen        */

    uint32_t mlme_state_current;           /* 3272: last APPLE_BCM_MLME_STATE       */
    uint32_t mlme_epoch_current;           /* 3276: last Epoch value                */

    uint64_t firmware_event_sequence;      /* 3280: monotonic per-event counter     */
    uint32_t mlme_journal_head;            /* 3288: next write slot (mod 8)         */
    uint32_t mlme_journal_count;           /* 3292: total journal writes            */
    struct apple_bcm_wifi_mlme_journal_entry
        mlme_journal[8];                   /* 3296: 8 x 40 = 320 bytes, ends 3616   */

    /* Version 70: association-request body and delivery receipt. */
    uint32_t assoc_req_frame_mode;         /* 3616: production value 2                    */
    uint32_t assoc_req_frame_source;       /* 3620: 0 none / 1 firmware / 2 synthesized   */
    uint32_t assoc_req_fixed_length;       /* 3624: fixed-field bytes (cap+listen[+curAP]) */
    uint32_t assoc_req_ie_length;          /* 3628: IE bytes in the request body          */
    uint32_t assoc_req_total_length;       /* 3632: total request body bytes              */
    uint16_t assoc_req_capability;         /* 3636: Capability Information (LE) used       */
    uint16_t assoc_req_listen_interval;    /* 3638: Listen Interval (LE) used             */
    uint8_t  assoc_req_has_ssid;           /* 3640: SSID element present                  */
    uint8_t  assoc_req_has_rates;          /* 3641: Supported Rates element present        */
    uint8_t  assoc_req_has_ext_rates;      /* 3642: Extended Supported Rates present        */
    uint8_t  assoc_req_has_rsne;           /* 3643: RSN element present                     */
    uint8_t  assoc_req_has_wmm;            /* 3644: WMM information element present          */
    uint8_t  assoc_result_sent_before_fw_assoc; /* 3645: MUST STAY 0                        */
    uint8_t  reserved_v70_pad0;            /* 3646: alignment pad                          */
    uint8_t  reserved_v70_pad1;            /* 3647: alignment pad                          */
    uint32_t assoc_req_frame_crc32;        /* 3648: CRC-32 (IEEE 802.3) of the body       */
    uint8_t  assoc_req_frame_first_32_bytes[32]; /* 3652: first 32 body bytes, ends 3684  */
    int32_t  assoc_result_generate_status; /* 3684: Generate...AssociationResult status    */
    int32_t  assoc_result_send_status;     /* 3688: WdiIndicateGenerated status            */
    uint32_t assoc_result_send_count;      /* 3692: ASSOCIATION_RESULT sends THIS connect  */

    /* Version 71: media, queue, EAPOL, and RX-ring telemetry. */
    uint32_t media_transition_mode;        /* 3696: APPLE_BCM_WIFI_MEDIA_MODE_*       */
    uint32_t initial_link_state;           /* 3700: state set before NetAdapterStart  */
    uint32_t current_media_state;          /* 3704: driver's authoritative state      */
    uint32_t set_link_state_call_count;    /* 3708: actual NetAdapterSetLinkState calls */
    uint32_t set_link_state_stage;         /* 3712: apple_bcm_wifi_media_set_stage    */
    uint32_t set_link_state_old_state;     /* 3716: state before latest actual call   */
    uint32_t set_link_state_new_state;     /* 3720: state passed by latest call       */
    uint32_t reserved_v71_pad0;            /* 3724: align event sequence              */
    uint64_t set_link_state_event_sequence;/* 3728: monotonic datapath event receipt  */
    uint32_t netadapter_start_enter;       /* 3736: NetAdapterStart call reached      */
    uint32_t tx_queue_start_count;         /* 3740: EvtStart(TX) calls                */
    uint32_t tx_queue_stop_count;          /* 3744: EvtStop(TX) calls                 */
    uint32_t rx_queue_start_count;         /* 3748: EvtStart(RX) calls                */
    uint32_t rx_queue_stop_count;          /* 3752: EvtStop(RX) calls                 */
    uint32_t firmware_eapol_rx;            /* 3756: firmware EAPOL frames observed    */
    uint32_t eapol_buffered;               /* 3760: EAPOL frames copied to pending FIFO */
    uint32_t eapol_released;               /* 3764: pending EAPOL moved to RX FIFO    */
    uint32_t eapol_buffer_overflow;        /* 3768: pending FIFO full drops           */
    uint32_t eapol_dropped_epoch_change;   /* 3772: pending frames cleared on teardown */
    uint64_t first_eapol_fw_sequence;      /* 3776: first firmware EAPOL event        */
    uint64_t first_eapol_release_sequence; /* 3784: first pending EAPOL release       */
    uint32_t rx_notification_enabled;      /* 3792: latest framework notification gate */
    uint32_t rx_notify_calls;              /* 3796: actual NetRxQueueNotify calls     */
    uint32_t rx_notify_calls_while_disabled;/* 3800: invariant, must stay zero        */
    uint32_t rx_notify_suppressed_disabled;/* 3804: staged frames while gate disabled */
    uint32_t rx_evt_advance_calls;         /* 3808: explicit v71 callback count       */
    uint32_t rx_packets_offered;           /* 3812: packets populated in RX ring      */
    uint32_t rx_packets_returned_to_os;    /* 3816: packets returned via BeginIndex   */
    uint32_t rx_packet_begin_before;       /* 3820: latest advance entry snapshot     */
    uint32_t rx_packet_end_before;         /* 3824 */
    uint32_t rx_packet_begin_after;        /* 3828: latest advance exit snapshot      */
    uint32_t rx_packet_end_after;          /* 3832 */
    uint32_t rx_fragment_begin_before;     /* 3836 */
    uint32_t rx_fragment_end_before;       /* 3840 */
    uint32_t rx_fragment_begin_after;      /* 3844 */
    uint32_t rx_fragment_end_after;        /* 3848 */
    uint32_t pending_eapol_peak;           /* 3852: max pending FIFO occupancy        */

    /* Version 72: single-queue TX topology. */
    uint32_t tx_peer_mode;                 /* 3856: production value 1             */
    uint32_t peer_add_skipped;             /* 3860: AddPeer intentionally omitted     */
    uint32_t peer_remove_skipped;          /* 3864: RemovePeer intentionally omitted  */
    uint32_t single_queue_connects;        /* 3868: connects completed in mode 1      */

    /* Version 73 (0.144.0.0): Native-Wi-Fi frame-format translation. */
    uint32_t native_wifi_frame_mode;       /* 3872: production value 1                */
    uint32_t rx_ethernet_to_dot11;         /* 3876: firmware frames wrapped for NDIS  */
    uint32_t rx_native_translate_failed;   /* 3880: invalid/oversized Ethernet input  */
    uint32_t rx_last_native_length;        /* 3884: latest wrapped RX byte length     */
    uint32_t tx_native_frames_seen;        /* 3888: valid OS 802.11+SNAP frames       */
    uint32_t tx_dot11_to_ethernet;         /* 3892: OS frames decapsulated for fw     */
    uint32_t tx_native_translate_failed;   /* 3896: native-looking frame malformed    */
    uint32_t tx_ethernet_passthrough;      /* 3900: mode 1 input already Ethernet     */
    uint32_t rx_last_frame_control;        /* 3904: synthesized little-endian FC      */
    uint32_t tx_last_frame_control;        /* 3908: latest native TX little-endian FC */
    uint32_t rx_last_layout_layer2_type;   /* 3912: NET_PACKET_LAYOUT value returned  */
    uint32_t rx_last_layout_l2_length;     /* 3916: driver-supplied value (zero=parse) */

    /* Version 74 (0.145.0.0): TX-status and DHCP submission correlation. */
    uint32_t tx_status_total;              /* 3920: firmware TX completions received   */
    uint32_t tx_status_completion_errors;  /* 3924: completion-header status != zero   */
    uint32_t tx_status_nonzero;            /* 3928: opaque tx_status field != zero      */
    uint32_t tx_status_last_request_id;     /* 3932: most recent completion request id   */
    uint32_t tx_status_last_completion;     /* 3936: completion-header status            */
    uint32_t tx_status_last_flow_ring;      /* 3940: firmware flow-ring id               */
    uint32_t tx_status_last_value;          /* 3944: opaque tx_status value              */
    uint32_t tx_status_last_metadata_len;   /* 3948: completion metadata length          */
    uint32_t dhcp_tx_submitted;             /* 3952: UDP 68->67 posts accepted by ring   */
    uint32_t dhcp_tx_completed;             /* 3956: correlated firmware TX completions  */
    uint32_t dhcp_tx_last_request_id;       /* 3960: last DHCP post/completion id         */
    uint32_t dhcp_tx_last_completion;       /* 3964: last DHCP completion-header status   */
    uint32_t dhcp_tx_last_status;           /* 3968: last DHCP opaque tx_status value     */
    uint32_t reserved_v74_pad;              /* 3972: preserve v74's 3976-byte ABI boundary */

    /*
     * Version 75 (0.147.0.0): non-secret ADD_CIPHER_KEYS sequencing receipt.
     * Key bytes are deliberately absent. These fields prove which key classes
     * WiFiCx delivered, whether their PASSIVE_LEVEL firmware writes completed,
     * and whether M3 was held until that authoritative result.
     */
    uint32_t key_requests_seen;             /* 3976: parsed ADD_CIPHER_KEYS requests      */
    uint32_t key_entries_seen;              /* 3980: key containers delivered             */
    uint32_t key_pairwise_queued;           /* 3984: encoded PTK-like keys                 */
    uint32_t key_group_queued;              /* 3988: encoded GTK/IGTK-like keys            */
    uint32_t key_workers_started;           /* 3992: PASSIVE workers entered               */
    uint32_t key_workers_completed;         /* 3996: firmware sequences returned           */
    uint32_t key_fw_success;                /* 4000: successful firmware sequences         */
    uint32_t key_fw_failure;                /* 4004: failed firmware sequences             */
    int32_t  key_last_fw_status;            /* 4008: latest sequence NTSTATUS              */
    uint32_t key_last_type;                 /* 4012: WDI_CIPHER_KEY_TYPE                   */
    uint32_t key_last_algorithm;            /* 4016: WDI_CIPHER_ALGORITHM                  */
    uint32_t key_last_direction;            /* 4020: WDI_CIPHER_KEY_DIRECTION              */
    uint32_t key_last_index;                /* 4024: CipherKeyID, or zero if absent        */
    uint32_t key_last_length;               /* 4028: key length only; never key material   */
    uint32_t key_last_rsc_present;          /* 4032: receive sequence count was delivered  */
    uint32_t key_m3_completed_after_fw;      /* 4036: async M3 completion reached           */

    /*
     * Version 76 (0.149.0.0): leaving D0 and the BAR access gate.
     *
     * MEASURED on the J514s, three times at the same instruction: a
     * PASSIVE_LEVEL TCM read through the BAR0 backplane window
     * (TcmBackplaneCopyOut -> HwRead32) took a synchronous external abort,
     * ESR 0x92000410, and killed the guest -- twice at runtime in boots whose
     * Wi-Fi never associated (about 200 s and 271 s), once 448 s into a boot
     * during Start -> Shut down with Fast Startup on (a hibernate, which
     * never calls ReleaseHardware). A BAR read only aborts like that
     * when the function does not decode it -- D3hot, or Memory Space Enable
     * clear -- and before 0.149 the driver registered no EvtDeviceD0Exit, so
     * the poll timer, WDI work items and the release-time quiesce all kept
     * touching BARs after the framework had already powered the function
     * down. These fields say whether and why the device left D0, which steps
     * ran while it was still decoding, and how many BAR accesses the gate
     * refused afterwards.
     *
     * d0_exit_target_state is the WDF_POWER_DEVICE_STATE (5 = D3Final for
     * stop/remove/restart; 2-4 for sleep, hibernate and Fast Startup);
     * d0_exit_plan and d0_exit_steps are APPLE_BCM_WIFI_D0_EXIT_* flags
     * (planned, then completed); the PnP and power-policy states are the
     * WDF_DEVICE_PNP_STATE / WDF_DEVICE_POWER_POLICY_STATE values seen inside
     * D0Exit, which name the transition that caused it (stop, remove,
     * surprise removal, rebalance, failed-restart). release_decode_* is the
     * config-space D0 proof taken right before the most recent quiesce reset
     * (enum apple_bcm_wifi_function_decode, config 0x04, PM control/status).
     */
    uint32_t d0_exit_count;                 /* 4040: EvtDeviceD0Exit calls this start     */
    uint32_t d0_exit_target_state;          /* 4044: WDF_POWER_DEVICE_STATE target        */
    uint32_t d0_exit_plan;                  /* 4048: APPLE_BCM_WIFI_D0_EXIT_* planned      */
    uint32_t d0_exit_steps;                 /* 4052: APPLE_BCM_WIFI_D0_EXIT_* completed    */
    uint32_t d0_exit_pnp_state;             /* 4056: WdfDeviceGetDevicePnpState            */
    uint32_t d0_exit_power_policy_state;    /* 4060: WdfDeviceGetDevicePowerPolicyState    */
    uint64_t d0_exit_uptime_100ns;          /* 4064: KeQueryInterruptTime at D0Exit entry  */
    uint32_t hw_gate_refusals;              /* 4072: BAR accesses refused, gate closed     */
    uint32_t release_decode_verdict;        /* 4076: enum apple_bcm_wifi_function_decode   */
    uint32_t release_decode_command_status; /* 4080: config 0x04 at the D0 proof           */
    uint32_t release_decode_pmcsr;          /* 4084: PM cap + 4 at the D0 proof            */
    uint32_t release_quiesce_site;          /* 4088: APPLE_BCM_WIFI_QUIESCE_SITE_*         */
    uint32_t release_gate_state;            /* 4092: APPLE_BCM_WIFI_RELEASE_GATE_*         */
    uint32_t d0_gate_reopen_count;          /* 4096: gate reopened by Prepare/D0Entry      */
    uint32_t reserved_v76_pad;              /* 4100: keep the record 8-byte sized          */
};

/* connect_step_mask bits (v67) -- OR'd in as each step of a connect is reached. */
#define APPLE_BCM_WIFI_CSTEP_PARSED       0x00000001u /* WDI_TASK_CONNECT parsed OK      */
#define APPLE_BCM_WIFI_CSTEP_TASK_CLAIMED 0x00000002u /* connect task slot claimed       */
#define APPLE_BCM_WIFI_CSTEP_FW_QUEUED    0x00000004u /* firmware join sequence queued   */
#define APPLE_BCM_WIFI_CSTEP_LINKUP       0x00000008u /* firmware LINK-up event seen     */
#define APPLE_BCM_WIFI_CSTEP_SERVICE_PEER 0x00000010u /* ServicePendingPeer ran (ADD)    */
#define APPLE_BCM_WIFI_CSTEP_ASSOC_SENT   0x00000020u /* ASSOCIATION_RESULT sent          */
#define APPLE_BCM_WIFI_CSTEP_LSC_SENT     0x00000040u /* LINK_STATE_CHANGE sent           */
#define APPLE_BCM_WIFI_CSTEP_M4_SENT      0x00000080u /* CONNECT_COMPLETE M4 sent         */
#define APPLE_BCM_WIFI_CSTEP_M3_DONE      0x00000100u /* connect M3 request completed     */
#define APPLE_BCM_WIFI_CSTEP_MEDIA_SET    0x00000200u /* NetAdapterSetLinkState called    */
#define APPLE_BCM_WIFI_CSTEP_OPTIMISTIC   0x00000400u /* connect completed at OID time    */

/*
 * proto_negotiate_state (v50). Flags, not an enum: several hold at once.
 * The negotiation itself is AppleBcmWifiHwNegotiateProtocolVersions(),
 * ported from brcmf_feat_attach()'s version block (feature.c:340-408).
 */
#define APPLE_BCM_WIFI_PROTO_NEG_ATTEMPTED 0x0001u
/* "join_ver" answered; proto_join_version is its major (feature.c:363-366). */
#define APPLE_BCM_WIFI_PROTO_NEG_JOIN_VER_OK 0x0002u
/* "wlc_ver" answered; proto_wlc_version holds major/minor. */
#define APPLE_BCM_WIFI_PROTO_NEG_WLC_VER_OK 0x0004u
/* join version came from the wlc_ver branch rule (14.2/14.4, 16.1+, >= 17
 * => v1; feature.c:26-35,368-386), not from "join_ver" itself. */
#define APPLE_BCM_WIFI_PROTO_NEG_JOIN_FROM_WLC 0x0008u
/* "scan_ver" answered; proto_scan_version is its major (feature.c:393-398). */
#define APPLE_BCM_WIFI_PROTO_NEG_SCAN_VER_OK 0x0010u
/* The "event_msgs_ext" int-GET probe succeeded (feature.c:353). */
#define APPLE_BCM_WIFI_PROTO_NEG_EVENT_MSGS_EXT 0x0020u
/* The firmware reported a join version the builders refuse (> 1): connects
 * will be refused by name until a builder for it exists. */
#define APPLE_BCM_WIFI_PROTO_NEG_JOIN_UNSUPPORTED 0x0040u
/* The firmware reported a scan version ScanCore refuses (> 2): scans will
 * be refused by name rather than sent in a guessed layout. */
#define APPLE_BCM_WIFI_PROTO_NEG_SCAN_UNSUPPORTED 0x0080u

/* event_mask_form (v50): which framing carried the 27-byte event mask. */
#define APPLE_BCM_WIFI_EVENT_MASK_NOT_SET 0u
#define APPLE_BCM_WIFI_EVENT_MASK_PLAIN 1u /* "event_msgs" */
#define APPLE_BCM_WIFI_EVENT_MASK_EXT 2u   /* "event_msgs_ext" (fweh.c:526) */

/* adapter_state (v50): how far EvtWifiDeviceCreateAdapter got. */
#define APPLE_BCM_WIFI_ADAPTER_NEVER_ASKED 0u
#define APPLE_BCM_WIFI_ADAPTER_REFUSED_NOT_READY 1u
#define APPLE_BCM_WIFI_ADAPTER_MAC_QUERY_FAILED 2u
#define APPLE_BCM_WIFI_ADAPTER_CREATE_FAILED 3u
#define APPLE_BCM_WIFI_ADAPTER_CREATED 4u

/* phy_probe_state (v50). OK = the iovar answered; ON = non-zero answer. */
#define APPLE_BCM_WIFI_PHY_PROBE_NMODE_OK 0x0001u
#define APPLE_BCM_WIFI_PHY_PROBE_NMODE_ON 0x0002u
#define APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_OK 0x0004u
#define APPLE_BCM_WIFI_PHY_PROBE_VHTMODE_ON 0x0008u
#define APPLE_BCM_WIFI_PHY_PROBE_HE_OK 0x0010u
#define APPLE_BCM_WIFI_PHY_PROBE_HE_ON 0x0020u
#define APPLE_BCM_WIFI_PHY_PROBE_RXCHAIN_OK 0x0040u
#define APPLE_BCM_WIFI_PHY_PROBE_TXCHAIN_OK 0x0080u
#define APPLE_BCM_WIFI_PHY_PROBE_CHANSPECS_OK 0x0100u

/* download_route: which mechanism carried the firmware download's posted
 * writes. NOT a preference order -- the route is decided once per start, at
 * download entry, from measured preconditions, and recorded here. */
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_NOT_REACHED 0u
/* Direct BAR2 bulk posted writes (memcpy_toio-equivalent, pcie.c:2064-2065). */
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DIRECT_BAR2 1u
/* The windowed BAR0 backplane route -- the pre-0.72 mechanism, kept as the
 * fallback; download_route_detail says why it was the one used. */
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BACKPLANE 2u
/* The TcmBackplaneRoute=0 operator experiment: the BAR2 backend proper,
 * through TcmInRange()'s own gates, unchanged by 0.72. */
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_BAR2_BACKEND 3u

/* download_route_detail: why the direct route was or was not taken. The
 * companion-bit rule applies: EVALUATED distinguishes "all clear" from a
 * pre-v49 record's zero. */
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_EVALUATED 0x1u
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_KNOB_DISABLED 0x2u
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_BAR2_UNMAPPED 0x4u
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_EDGE_MISSING 0x8u
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_GATE_UNPROVEN 0x10u
/* The one-word BAR2 decode probe's ladder (see TcmDirectProveBar2Decode):
 * each is set once its step COMPLETED. */
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_PLAN_REFUSED 0x20u
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_STATUS_UNREADABLE 0x40u
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_WRITTEN 0x80u
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_ABORT_LATCHED 0x100u
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_READBACK_MISMATCH 0x200u
/* THE VERDICT: BAR2 stored a posted word and the licensed window read it
 * back. Only this arms the direct bulk route. */
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PROBE_PROVEN 0x400u
/* A write issued while the direct route was armed failed the per-access
 * planner re-check and fell back to the windowed route (e.g. the unsigned
 * reset vector at TCM+0, which sits below RamBase by design). */
#define APPLE_BCM_WIFI_DOWNLOAD_ROUTE_DETAIL_PLAN_REFUSED_FALLBACK 0x800u

/* start_disposition: the hardware layer's own record of the stage the start
 * ended on. Stamped at the decisive exits in AppleBcmWifiHardware.c, so it
 * survives even if a layer above turns the failure into a started devnode. */
#define APPLE_BCM_WIFI_START_DISPOSITION_NONE 0u
#define APPLE_BCM_WIFI_START_DISPOSITION_DOWNLOAD_FAILED 1u
#define APPLE_BCM_WIFI_START_DISPOSITION_FIRMWARE_UP 2u
#define APPLE_BCM_WIFI_START_DISPOSITION_GETVER_TIMEOUT 3u
#define APPLE_BCM_WIFI_START_DISPOSITION_GETVER_FAILED 4u
#define APPLE_BCM_WIFI_START_DISPOSITION_TRANSPORT_ALIVE 5u

/* getver_fail_action: what the driver DID about a failed GET_VERSION. */
#define APPLE_BCM_WIFI_GETVER_FAIL_RECORDED 0x1u
#define APPLE_BCM_WIFI_GETVER_FAIL_MARKED_FAILED 0x2u
#define APPLE_BCM_WIFI_GETVER_FAIL_NO_DEVICE_HANDLE 0x4u

/* Both ends of the probed range succeeded. PROVEN is set only with both. */
#define APPLE_BCM_WIFI_TCM_GATE_LOW_PROVEN 0x0200u
#define APPLE_BCM_WIFI_TCM_GATE_HIGH_PROVEN 0x0400u
/* The gate ran at download entry, before the image copy, where both ends are
 * non-destructive -- rather than lazily from the first read-back. */
#define APPLE_BCM_WIFI_TCM_GATE_EARLY 0x0800u
/* A fully proven, early, two-ended gate. */
#define APPLE_BCM_WIFI_TCM_GATE_FULLY_PROVEN 0xFFFu

#define APPLE_BCM_WIFI_TCM_GATE_SAMPLED_STATUS_POST_HI 0x10u
#define APPLE_BCM_WIFI_TCM_GATE_SAMPLED_READBACK_HI 0x20u
#define APPLE_BCM_WIFI_TCM_GATE_SAMPLED_TARGET_HI 0x40u

/* The gate's progress. Ordered, and each is set only once its step COMPLETED,
 * so the record names the last thing that succeeded. */
#define APPLE_BCM_WIFI_TCM_GATE_NOT_ATTEMPTED 0u
#define APPLE_BCM_WIFI_TCM_GATE_ATTEMPTED 0x0001u
#define APPLE_BCM_WIFI_TCM_GATE_STATUS_PRE_READ 0x0002u
/* The W1C actually took: the error bits read back clear. A write returning
 * success is not the same as the register accepting it. */
#define APPLE_BCM_WIFI_TCM_GATE_ERRORS_CLEARED 0x0004u
#define APPLE_BCM_WIFI_TCM_GATE_PROBE_WRITTEN 0x0008u
#define APPLE_BCM_WIFI_TCM_GATE_STATUS_POST_READ 0x0010u
/* No abort latched by the posted write -- the endpoint accepted it. */
#define APPLE_BCM_WIFI_TCM_GATE_NO_ABORT 0x0020u
#define APPLE_BCM_WIFI_TCM_GATE_READBACK_TAKEN 0x0040u
#define APPLE_BCM_WIFI_TCM_GATE_READBACK_MATCHED 0x0080u
/* THE VERDICT. Only this licenses a backplane TCM read. */
#define APPLE_BCM_WIFI_TCM_GATE_PROVEN 0x0100u
/* At least one read was refused because the verdict was absent. */
#define APPLE_BCM_WIFI_TCM_GATE_REFUSED 0x8000u

/* Which words were genuinely taken. Zero is "not sampled", never "read as
 * zero" -- the companion-bit rule. */
#define APPLE_BCM_WIFI_TCM_GATE_SAMPLED_STATUS_PRE 0x1u
#define APPLE_BCM_WIFI_TCM_GATE_SAMPLED_STATUS_POST 0x2u
#define APPLE_BCM_WIFI_TCM_GATE_SAMPLED_READBACK 0x4u
#define APPLE_BCM_WIFI_TCM_GATE_SAMPLED_TARGET 0x8u

/* The PCI Status error bits live in the UPPER half of the Command/Status
 * dword at config 0x04. APPLE_BCM_WIFI_PCI_STATUS_ERROR_MASK (0xf900) is
 * already defined in AppleBcmWifiCore.h in status-register space; this is the
 * same mask positioned for the combined dword. All RW1C -- any of them
 * latched after a posted write means the endpoint did not accept it. */
#define APPLE_BCM_WIFI_PCI_CFG_STATUS_ERROR_DWORD_MASK                         \
    (APPLE_BCM_WIFI_PCI_STATUS_ERROR_MASK << 16)

/* firmware_wait_ms (offset 372) is DERIVED, not measured:
 * FW_SETTLE_MS + iterations * FW_POLL_INTERVAL_MS. Use
 * firmware_wait_elapsed_100ns for elapsed time and firmware_poll_iterations
 * (offset 472) for the raw count. Kept for continuity with older records. */
#define APPLE_BCM_WIFI_WAIT_MS_IS_DERIVED 1

/* The host-ready doorbell, receipted. Zero is "AppleBcmWifiHwStartDatapath()
 * never got that far", which is distinct from every value below. */
#define APPLE_BCM_WIFI_HOST_READY_NOT_REACHED 0u
/* Control flow reached the host-ready decision. This is what datapath_step
 * HOST_READY_DONE actually meant all along. */
#define APPLE_BCM_WIFI_HOST_READY_REACHED 0x0001u
/* The firmware advertised HOSTRDY_DB1 in its shared flags. */
#define APPLE_BCM_WIFI_HOST_READY_ADVERTISED 0x0002u
/* The Pcie2Write32 to H2DMailbox1 was issued... */
#define APPLE_BCM_WIFI_HOST_READY_WRITTEN 0x0004u
/* ...and returned. Straddled, like the H2D doorbell, so an MMIO write that
 * does not come back is separable from one never attempted. */
#define APPLE_BCM_WIFI_HOST_READY_RETURNED 0x0008u
/* Written because HostReadyForce was set, NOT because the firmware asked.
 * A forced write must never read as an advertised one. */
#define APPLE_BCM_WIFI_HOST_READY_FORCED 0x0010u
/* Reached, not advertised, not forced -- so no doorbell was written and the
 * firmware was never told the host is ready. THE SIGNATURE TO LOOK FOR. */
#define APPLE_BCM_WIFI_HOST_READY_SKIPPED 0x8000u

/*
 * The attach watchdog reset, receipted (watchdog_reset_state, v45). Zero is
 * "AppleBcmWifiHwWatchdogReset() never ran". Bits are set in program order,
 * so the record names the last step that succeeded.
 */
#define APPLE_BCM_WIFI_WATCHDOG_ATTEMPTED 0x0001u
/* The rev>=65 scoped SSRESET branch (pcie.c:767-788) was taken... */
#define APPLE_BCM_WIFI_WATCHDOG_SSRESET_BRANCH 0x0002u
/* ...and the scope mask included ALL_FN (PCIe2 rev < 66 only; on this
 * rev-74 part it is F0-only and this bit stays clear by construction). */
#define APPLE_BCM_WIFI_WATCHDOG_SSRESET_ALL_FN 0x0004u
/* The pre-ack CC intstatus sample was taken; watchdog_intstatus_pre is
 * real, not a zero that was never stamped. */
#define APPLE_BCM_WIFI_WATCHDOG_INTSTATUS_PRE_READ 0x0008u
/* The W1C ack of the SSRESET-done bit was written (pcie.c:784-787). */
#define APPLE_BCM_WIFI_WATCHDOG_SSRESET_ACKED 0x0010u
/* The post-ack read-only intstatus sample was taken; additive over the
 * reference, so the record can say whether the W1C took. */
#define APPLE_BCM_WIFI_WATCHDOG_INTSTATUS_POST_READ 0x0020u
/* The legacy rev<65 bare watchdog=4 branch was taken instead. */
#define APPLE_BCM_WIFI_WATCHDOG_LEGACY_BRANCH 0x0040u
/* The post-reset MAILBOXINT read (pcie.c:2238-2246) completed;
 * watchdog_mailboxint carries the value. */
#define APPLE_BCM_WIFI_WATCHDOG_MAILBOXINT_READ 0x0080u
/* ...and a non-0xffffffff value was written back as the ack. */
#define APPLE_BCM_WIFI_WATCHDOG_MAILBOXINT_ACKED 0x0100u

/*
 * attach_kind (v46). Which kind of start THIS record describes, for the
 * device object it belongs to. Zero is "a pre-0.69 record, or PrepareHardware
 * never ran". FIRST vs REATTACH is decided from prepare_hardware_count /
 * release_hardware_count, both per device object -- so REATTACH means "a
 * KMDF warm restart on this same instance", and a devnode REMOVE between
 * starts resets it to FIRST by construction (the v31 start_uptime_100ns
 * receipt is the cross-instance signal).
 */
#define APPLE_BCM_WIFI_ATTACH_KIND_FIRST 1u
#define APPLE_BCM_WIFI_ATTACH_KIND_REATTACH 2u

/*
 * The release-time F0-scoped quiesce reset, receipted (release_quiesce_state,
 * v46). Zero is "EvtDeviceReleaseHardware never reached the quiesce" -- a
 * pre-0.69 record, or a synthetic device. The SKIPPED_* bits are refusals,
 * each keyed to a precondition the reset's own bus accesses depend on; any of
 * them means NO device access was issued, which is the fail-closed outcome.
 * The reset itself is AppleBcmWifiHwWatchdogReset() in its RELEASE slot: the
 * identical rev>=65 PCIe-F0 SSRESET the attach path runs (pcie.c:767-788,
 * F0-only scope on this PCIe2 rev-74 part), so Bluetooth's function 1 is
 * untouched by construction; its program-order receipt goes to
 * release_watchdog_state so the attach record survives verbatim.
 */
#define APPLE_BCM_WIFI_RELEASE_QUIESCE_ATTEMPTED 0x0001u
/* ChipIdentified was FALSE: identify never completed this start, so the
 * ChipCommon/PCIe2 addresses the reset writes through were never proven. */
#define APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_CHIP 0x0002u
/* BAR0 was already unmapped (PrepareHardware's own unwind ran first; the
 * framework calls ReleaseHardware a second time after a failed prepare). */
#define APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BAR0 0x0004u
/* The BUS_INTERFACE_STANDARD was already released; the windowed backplane
 * route needs config-space access and must not be re-acquired mid-teardown. */
#define APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NO_BUS 0x0008u
/* The release-slot watchdog reset ran to completion... */
#define APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_RAN 0x0010u
/* ...or returned a failure; release_quiesce_status says which one, and
 * release_watchdog_state says how far it got. Teardown continues either way
 * -- the next attach's own SSRESET is the recovery, exactly as it is for a
 * state inherited from iBoot on a cold boot. */
#define APPLE_BCM_WIFI_RELEASE_QUIESCE_RESET_FAILED 0x0020u
/* v76: the BAR access gate was closed -- EvtDeviceD0Exit already ran (and,
 * for D3Final, already quiesced: release_quiesce_site says where), or a
 * failed D0 entry closed it. The function is out of D0 by the WDF callback
 * order, so no config or BAR access was issued for this attempt. */
#define APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NOT_D0 0x0040u
/* v76: the config-space proof taken just before the reset said the function
 * was not in D0 or not decoding memory (release_decode_verdict says which).
 * No BAR access was issued. */
#define APPLE_BCM_WIFI_RELEASE_QUIESCE_SKIPPED_NOT_DECODING 0x0080u

/* v76: where the most recent quiesce attempt ran (release_quiesce_site).
 * Zero is "never attempted". */
#define APPLE_BCM_WIFI_QUIESCE_SITE_RELEASE_HARDWARE 1u
#define APPLE_BCM_WIFI_QUIESCE_SITE_D0_EXIT 2u
#define APPLE_BCM_WIFI_QUIESCE_SITE_D0_ENTRY_FAILED 3u
#define APPLE_BCM_WIFI_QUIESCE_SITE_D0_POST_FAILED 4u

/* v76: what EvtDeviceReleaseHardware found (release_gate_state). */
/* The gate was already closed on entry: D0Exit (or a failed D0 entry) ran. */
#define APPLE_BCM_WIFI_RELEASE_GATE_CLOSED_ON_ENTRY 0x0001u
/* ...and a quiesce had already been attempted while the function was in D0
 * (D0Exit or a failed D0 entry), so that receipt -- release_quiesce_state
 * and release_quiesce_site, ran or refused -- was kept as it is. */
#define APPLE_BCM_WIFI_RELEASE_GATE_QUIESCED_IN_D0 0x0002u
/* The gate was open, so ReleaseHardware ran HwStop and the quiesce itself
 * (a PrepareHardware failure: the function never left D0). */
#define APPLE_BCM_WIFI_RELEASE_GATE_OPEN_QUIESCED_HERE 0x0004u
/* ReleaseHardware closed the gate before the DART handback and unmap. */
#define APPLE_BCM_WIFI_RELEASE_GATE_CLOSED_HERE 0x0008u

/*
 * The H2D doorbell / mailbox-data selection, receipted
 * (mailbox_select_state, v45). Zero is "shared-info parsing never reached
 * the selection". The register pair chosen lands in mailbox_h2d_mb0/1.
 */
#define APPLE_BCM_WIFI_MB_SELECT_SAMPLED 0x0001u
/* The firmware's shared flags carried BRCMF_PCIE_SHARED_DAR. */
#define APPLE_BCM_WIFI_MB_SELECT_DAR 0x0002u
/* The DAR register pair (0xA20/0xA24) was selected... */
#define APPLE_BCM_WIFI_MB_SELECT_DAR_REGS 0x0004u
/* ...or the legacy pair (0x140/0x144) was. Exactly one of these is set
 * whenever SAMPLED is. */
#define APPLE_BCM_WIFI_MB_SELECT_LEGACY_REGS 0x0008u
/* Mailbox data travels as 0x23/0x24 messages on the control rings
 * (pcie.c:1841-1843: shared v6+ without USE_MAILBOX)... */
#define APPLE_BCM_WIFI_MB_SELECT_VIA_CTL 0x0010u
/* ...or as TCM words rung via the SBMBX config write (pcie.c:914-915). */
#define APPLE_BCM_WIFI_MB_SELECT_TCM_MAILBOX 0x0020u

/*
 * The host_cap/host_cap2 write into the shared block, receipted
 * (host_cap_state, v45). Zero is "shared-info parsing never got there".
 */
#define APPLE_BCM_WIFI_HOSTCAP_STATE_REACHED 0x0001u
/* Shared version >= 6, so the reference writes host_cap (pcie.c:1846-1861);
 * host_cap_value carries what was written. */
#define APPLE_BCM_WIFI_HOSTCAP_STATE_VERSION_GE6 0x0002u
/* The host_cap TCM write was accepted... */
#define APPLE_BCM_WIFI_HOSTCAP_STATE_WRITTEN 0x0004u
/* ...and so was the host_cap2 = 0 write. */
#define APPLE_BCM_WIFI_HOSTCAP_STATE_CAP2_WRITTEN 0x0008u
/* Shared version 5: the reference returns before the v6 features and never
 * writes host_cap (pcie.c:1834-1836) -- a decision, not a gap. */
#define APPLE_BCM_WIFI_HOSTCAP_STATE_SKIPPED_VERSION 0x0010u
/* DS_INBAND_DW (0x2000) was ORed into host_cap by the HostCapDsInbandDw
 * knob (v47). The reference NEVER sets it (pcie.c:1856 writes DS_NO_OOB_DW
 * alone), so a record carrying this bit describes an experiment, not
 * parity. */
#define APPLE_BCM_WIFI_HOSTCAP_STATE_DS_INBAND_FORCED 0x0020u

/*
 * The stage-13 timeout's raw control-ring indices (v47), receipted so a
 * zero index can never be mistaken for a refused TCM read. SAMPLED is set
 * whenever the timeout block ran; each _OK bit licenses its bare field.
 */
#define APPLE_BCM_WIFI_GETVER_TIMEOUT_SAMPLED 0x0001u
#define APPLE_BCM_WIFI_GETVER_TIMEOUT_D2H_WIDX_OK 0x0002u
#define APPLE_BCM_WIFI_GETVER_TIMEOUT_H2D_RIDX_OK 0x0004u

/*
 * dma_idx_state (v48). Zero is "nothing recorded". Exactly one MODE_* bit is
 * set once AppleBcmWifiHwInitRings() has decided; the FALLBACK_* bits name
 * WHY a decision on an advertising firmware still landed on TCM (the
 * reference's own fallback is the alloc one, pcie.c:1418-1419; GEOMETRY is
 * this driver's refusal of ring counts no layout can be computed from).
 * HOSTADDR_PROGRAMMED means all eight ringinfo hostaddr words were accepted
 * by TCM -- MODE_DMA without it never runs (the start fails instead).
 * The *_SAMPLED bits receipt the two sampling sites; each *_OK bit licenses
 * its bare index field, companion-bit rule as everywhere else.
 */
#define APPLE_BCM_WIFI_DMA_IDX_MODE_TCM 0x00000001u
#define APPLE_BCM_WIFI_DMA_IDX_MODE_DMA 0x00000002u
#define APPLE_BCM_WIFI_DMA_IDX_FALLBACK_ALLOC 0x00000004u
#define APPLE_BCM_WIFI_DMA_IDX_FALLBACK_GEOMETRY 0x00000008u
#define APPLE_BCM_WIFI_DMA_IDX_HOSTADDR_PROGRAMMED 0x00000010u
#define APPLE_BCM_WIFI_DMA_IDX_SUBMIT_SAMPLED 0x00000020u
#define APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_SAMPLED 0x00000040u
#define APPLE_BCM_WIFI_DMA_IDX_SUBMIT_H2D_W_OK 0x00000100u
#define APPLE_BCM_WIFI_DMA_IDX_SUBMIT_D2H_R_OK 0x00000200u
#define APPLE_BCM_WIFI_DMA_IDX_SUBMIT_D2H_W_OK 0x00000400u
#define APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_H2D_W_OK 0x00000800u
#define APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_D2H_R_OK 0x00001000u
#define APPLE_BCM_WIFI_DMA_IDX_TIMEOUT_D2H_W_OK 0x00002000u

/* How many publish sites the record remembers, newest LAST. The history is
 * split across two appended arrays that are read as one sequence; see the
 * version-37 note above. */
#define APPLE_BCM_WIFI_PUBLISH_HISTORY_DEPTH 32u
#define APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT 16u

/* How many whole starts are retained in generation-keyed slots. The value
 * name is APPLE_BCM_WIFI_TELEMETRY_SLOT_PREFIX with the slot digit appended,
 * and the slot is start_generation % this. */
/*
 * WIDENED 4 -> 16 (0.60.0.0). MEASURED 2026-08-06: generation 109 -- one of
 * only two starts that has ever completed signed boot -- was destroyed by
 * generation 125, because 109 % 4 == 125 % 4. Four slots against a counter
 * that advances every start means a retained record survives exactly three
 * further starts, and a night of cold-boot cycling burns three in minutes.
 *
 * The retention the mirror was added for was therefore real but far too
 * short: it saved gen 93's successor and lost gen 109.
 *
 * TWENTY-FOUR, NOT SIXTEEN, AND THE HOST TEST IS WHY. 109 and 125 are exactly
 * 16 apart, so a 16-slot ring reproduces the very collision that destroyed
 * the record -- the assertion written to pin the incident failed against the
 * first fix proposed for it. 24 survives 23 starts and is not a power of two,
 * so it does not alias with the binary strides a retry storm tends to
 * produce. The cost is registry space (24 x 1560 bytes, ~37 KB) and nothing
 * else: each publish still writes exactly ONE slot, so the per-publish cost
 * is unchanged.
 *
 * This is not a substitute for saving an interesting record off-box the
 * moment it appears. Nothing bounded ever is.
 */
#define APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT 24u
#define APPLE_BCM_WIFI_TELEMETRY_SLOT_PREFIX L"AppleBcmWifiStartTelemetryGen"

/*
 * WHICH CALL SITE WROTE THE RECORD. Zero is "no publish has completed", which
 * cannot happen in a record that exists -- so a zero here means an older
 * driver, not a missing publish.
 */
#define APPLE_BCM_WIFI_PUBLISH_SITE_NONE 0u
#define APPLE_BCM_WIFI_PUBLISH_SITE_SET_STAGE 1u
#define APPLE_BCM_WIFI_PUBLISH_SITE_PREPARE_HARDWARE_END 2u
#define APPLE_BCM_WIFI_PUBLISH_SITE_D0_ENTRY_ATTACH 3u
#define APPLE_BCM_WIFI_PUBLISH_SITE_D0_POST_FAILED 4u
#define APPLE_BCM_WIFI_PUBLISH_SITE_D0_POST_COMPLETE 5u
#define APPLE_BCM_WIFI_PUBLISH_SITE_HARDWARE_PROBE 6u
#define APPLE_BCM_WIFI_PUBLISH_SITE_PRE_FIRST_DOORBELL 7u
#define APPLE_BCM_WIFI_PUBLISH_SITE_POST_FIRST_DOORBELL 8u
#define APPLE_BCM_WIFI_PUBLISH_SITE_DATAPATH_STEP 9u
#define APPLE_BCM_WIFI_PUBLISH_SITE_RELEASE_HARDWARE 10u
/* ---- Added in 0.56.0.0. ----
 *
 * MEASURED 2026-08-06, 0.55 gen 97: publish_site_history read
 *
 *     3  6 6 6 6 6 6 6  1  4  10 10 10 10 10 10
 *
 * -- a complete narrative of a start, in sixteen bytes, and the first record
 * in this driver to show SEQUENCE rather than one terminal state. Attach, a
 * run of seven, the stage stamp, the D0-post failure, a six-step unwind
 * ending at RELEASE_COMPLETE.
 *
 * But the seven are all HARDWARE_PROBE, and HARDWARE_PROBE was a catch-all
 * shared by thirteen call sites across four unrelated subsystems -- the
 * download's step markers, the post-release SRAM sample, the BAR2 liveness
 * probe, the backplane sweep and the aperture probe. Seven of them in a row
 * is consistent with "the download completed all six steps and the
 * post-release sample ran", and equally consistent with several other
 * compositions, and the history cannot say which.
 *
 * A trace whose most interesting run of entries is a catch-all is a trace
 * that still needs a second question asked. So the catch-all is split. Site 6
 * survives as a genuine catch-all for anything not yet named, which is the
 * honest thing for it to be.
 */
#define APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP 11u
#define APPLE_BCM_WIFI_PUBLISH_SITE_POST_RELEASE_SAMPLE 12u
#define APPLE_BCM_WIFI_PUBLISH_SITE_TCM_RAMBASE_PROBE 13u
#define APPLE_BCM_WIFI_PUBLISH_SITE_BACKPLANE_PROBE 14u
#define APPLE_BCM_WIFI_PUBLISH_SITE_TCM_APERTURE_PROBE 15u
#define APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_ENTRY 16u
/* A download-entry ladder rung (v43): download_entry_step names the rung. */
#define APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_ENTRY_STEP 17u
/* The GET_VERSION verdict (v49): flushed BEFORE WdfDeviceSetFailed() so the
 * record survives whatever PnP teardown the failure report triggers. */
#define APPLE_BCM_WIFI_PUBLISH_SITE_GETVER_VERDICT 18u
#define APPLE_BCM_WIFI_PUBLISH_SITE_WDI_DISPATCH 19u
#define APPLE_BCM_WIFI_PUBLISH_SITE_CIPHER_KEYS 20u
/* EvtDeviceD0Exit (v76): flushed after the D0-exit plan has run, so a
 * record whose last site is 21 says the device left D0 cleanly. */
#define APPLE_BCM_WIFI_PUBLISH_SITE_D0_EXIT 21u

/* Ordered. Each is stamped once its step has COMPLETED, so the record names
 * the last thing that finished and the fault is in whatever comes next. */
#define APPLE_BCM_WIFI_DATAPATH_STEP_NOT_ENTERED 0u
#define APPLE_BCM_WIFI_DATAPATH_STEP_ENTERED 1u
#define APPLE_BCM_WIFI_DATAPATH_STEP_IOCTLRESP_POSTED 2u
#define APPLE_BCM_WIFI_DATAPATH_STEP_EVENT_BUFFERS_POSTED 3u
#define APPLE_BCM_WIFI_DATAPATH_STEP_RX_BUFFERS_POSTED 4u
#define APPLE_BCM_WIFI_DATAPATH_STEP_MAILBOX_UNMASKED 5u
#define APPLE_BCM_WIFI_DATAPATH_STEP_HOST_READY_DONE 6u
#define APPLE_BCM_WIFI_DATAPATH_STEP_COMPLETE 7u

/* Receipts for the msgbuf block. Each is set ONLY when the TcmRead16 that
 * produced the half actually returned TRUE, so zero is always "not taken",
 * never "read as zero". */
#define APPLE_BCM_WIFI_MSGBUF_H2D_BEFORE_HOST_OK 0x00000001u
#define APPLE_BCM_WIFI_MSGBUF_H2D_BEFORE_DEV_OK 0x00000002u
#define APPLE_BCM_WIFI_MSGBUF_H2D_AFTER_HOST_OK 0x00000004u
#define APPLE_BCM_WIFI_MSGBUF_H2D_AFTER_DEV_OK 0x00000008u
#define APPLE_BCM_WIFI_MSGBUF_D2H_BEFORE_HOST_OK 0x00000010u
#define APPLE_BCM_WIFI_MSGBUF_D2H_BEFORE_DEV_OK 0x00000020u
#define APPLE_BCM_WIFI_MSGBUF_D2H_AFTER_HOST_OK 0x00000040u
#define APPLE_BCM_WIFI_MSGBUF_D2H_AFTER_DEV_OK 0x00000080u
#define APPLE_BCM_WIFI_MSGBUF_TIMEOUT_H2D_HOST_OK 0x00000100u
#define APPLE_BCM_WIFI_MSGBUF_TIMEOUT_H2D_DEV_OK 0x00000200u
#define APPLE_BCM_WIFI_MSGBUF_TIMEOUT_D2H_HOST_OK 0x00000400u
#define APPLE_BCM_WIFI_MSGBUF_TIMEOUT_D2H_DEV_OK 0x00000800u
/* AppleBcmWifiRingSubmitLocked() reached the sample site at least once. Without
 * this, "no index moved" cannot be told from "the submit path never ran". */
#define APPLE_BCM_WIFI_MSGBUF_SUBMIT_SITE_REACHED 0x00001000u
/* The _before pair is latched. Distinguishes a genuine index of 0 at the first
 * doorbell from a baseline that was never captured. */
#define APPLE_BCM_WIFI_MSGBUF_BEFORE_LATCHED 0x00002000u
/* doorbell_address / doorbell_value hold what AppleBcmWifiRingDoorbell()
 * really wrote, not what the reader assumed it would write. */
#define APPLE_BCM_WIFI_MSGBUF_DOORBELL_ARMED 0x00004000u
/* The stamp-and-flush before the FIRST doorbell was issued. It is issued
 * through the ordinary publish, so it is REFUSED (and counted in
 * publish_irql_refusals) if the first submit ever reaches this point above
 * PASSIVE_LEVEL -- which on the backplane route it cannot, because that
 * route's submit runs under a KMUTEX at PASSIVE by construction. */
#define APPLE_BCM_WIFI_MSGBUF_FIRST_DOORBELL_FLUSHED 0x00008000u
/* AppleBcmWifiHwServiceRings() / AppleBcmWifiHwPollService() were entered at
 * least once. Separates a pass count of 0 from an uninstrumented build. */
#define APPLE_BCM_WIFI_MSGBUF_SERVICE_RINGS_ENTERED 0x00010000u
#define APPLE_BCM_WIFI_MSGBUF_POLL_SERVICE_ENTERED 0x00020000u
/* The timeout sample ran at all -- i.e. AppleBcmWifiHwIoctl() took its
 * timeout branch. A record with none of the TIMEOUT_* bits and this bit clear
 * simply never timed out. */
#define APPLE_BCM_WIFI_MSGBUF_TIMEOUT_SAMPLED 0x00040000u
/* ---- Added in 0.54.0.0 alongside the version-35 block. ----
 *
 * The pre-doorbell publish RETURNED. Set after the call, so it can only ever
 * appear in a LATER record -- which is the point: if the pre-doorbell record
 * is the last one and this bit is clear in every record, the flush itself
 * (ZwFlushKey, synchronous hive I/O inside a PnP start callback) is where
 * execution stopped, and that is a completely different fault from the
 * doorbell. gen 93 could not distinguish the two. */
#define APPLE_BCM_WIFI_MSGBUF_FIRST_FLUSH_RETURNED 0x00080000u
/* The Pcie2Write32 that IS the doorbell returned. DOORBELL_ARMED means only
 * that it was ATTEMPTED -- the address and value are stamped before the write
 * so they survive a write that never comes back. */
#define APPLE_BCM_WIFI_MSGBUF_DOORBELL_RETURNED 0x00100000u
/* The second flush, placed AFTER the first doorbell, was attempted. The pair
 * brackets the doorbell: a record from PRE_FIRST_DOORBELL means execution
 * stopped at or before it, one from POST_FIRST_DOORBELL means it completed. */
#define APPLE_BCM_WIFI_MSGBUF_POST_DOORBELL_FLUSHED 0x00200000u
/* A doorbell on a ring other than the control submit ring was deliberately
 * NOT sampled. 0.53 sampled every doorbell, which added four TCM reads to
 * each of up to 256 RX-buffer posts -- roughly a thousand extra config-space
 * window moves that 0.52 never performed, inside the very region gen 93
 * stopped in. The indices that matter all live on the control ring. */
#define APPLE_BCM_WIFI_MSGBUF_SAMPLE_SKIPPED_NON_CONTROL 0x00400000u

/* Extract the two halves of a packed index word. */
#define APPLE_BCM_WIFI_MSGBUF_HOST_INDEX(word) ((uint16_t)((word) & 0xffffu))
#define APPLE_BCM_WIFI_MSGBUF_DEVICE_INDEX(word)                               \
    ((uint16_t)(((word) >> 16) & 0xffffu))

#define APPLE_BCM_WIFI_POST_RELEASE_SAMPLES 4u
#define APPLE_BCM_WIFI_POST_RELEASE_BEFORE_TAKEN 0x1u
#define APPLE_BCM_WIFI_POST_RELEASE_AFTER_TAKEN 0x2u
/* The signed bootloader's verdict area was actually READ. Without this,
 * firmware_vstatus reading all zeros is ambiguous between "the bootloader
 * wrote nothing" and "the liveness gate skipped the read" -- and MEASURED
 * 2026-08-06, gen 67, it was the second. No ABI bump: this is a new bit in an
 * existing word, which is exactly what the reserved bits are for. */
#define APPLE_BCM_WIFI_POST_RELEASE_VSTATUS_READ 0x4u

/* Ordered: each is stamped and flushed only once its step has COMPLETED, so
 * the record names the last thing that finished, and the failure is in
 * whatever comes next. */
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_NONE 0u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_IMAGE_COPIED 1u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_READBACK_VERIFIED 2u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_SHARED_WORD_ZEROED 3u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_TRAILER_BUILT 4u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_CA7_RELEASE_ISSUED 5u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_WAIT_ENTERED 6u

/*
 * THE DOWNLOAD-ENTRY LADDER (v43, 0.66.0.0). Rungs, in execution order,
 * through AppleBcmWifiHwDownloadFirmware() and the backplane gate and copy
 * beneath it -- the span between the DOWNLOAD_ENTRY flush and the first
 * DOWNLOAD_STEP publish, which until now published nothing at all.
 *
 * Zero is "the function was never entered". The GATE_* rungs are stamped
 * only on the backplane route; a record that goes from ARMED_PUBLISHED
 * straight to COPY_ENTERED is the direct-BAR2 route (or a gate short-circuit
 * on an already-attempted start). The two *_ARMED rungs mean "the very next
 * device access is the read-back at the recorded end" and are the only rungs
 * flushed mid-gate -- see the fabric-asymmetry note on the v43 append block.
 * COPY_PROGRESS recurs by design; every other rung is stamped once.
 */
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_NOT_ENTERED 0u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_ENTERED 1u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_PLAN_RECORDED 2u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_RAMBASE_PROBE_DONE 3u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_CFG_SNAPSHOT_DONE 4u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_APERTURE_PROBED 5u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_STATE_ENTERED 6u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_REEDGE_DONE 7u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_ARMED_PUBLISHED 8u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_ENTERED 9u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_WINDOWED 10u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_ARMED 11u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_LOW_DONE 12u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_HIGH_WINDOWED 13u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_HIGH_ARMED 14u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_GATE_HIGH_DONE 15u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_COPY_ENTERED 16u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_COPY_PROGRESS 17u
#define APPLE_BCM_WIFI_DOWNLOAD_ENTRY_COPY_RETURNED 18u

/*
 * firmware_seed_state (v44). Zero is "nothing recorded" -- a pre-0.67 record
 * or a start that never reached the seed -- which is why RECORDED is a bit
 * and not implied. FORCED means the bytes came from FwSeedOverride, not the
 * RNG; a forced seed must never read as an organic one. OVERRIDE_MALFORMED
 * means an override VALUE existed and was refused (wrong type or not exactly
 * 0x100 bytes), and the boot proceeded on the RNG seed -- so "knob believed
 * set and not in force" is visible in the record, the failure mode the
 * FwUpTimeoutMs receipt exists for.
 */
#define APPLE_BCM_WIFI_SEED_STATE_NONE 0u
#define APPLE_BCM_WIFI_SEED_STATE_RECORDED 0x1u
#define APPLE_BCM_WIFI_SEED_STATE_FORCED 0x2u
#define APPLE_BCM_WIFI_SEED_STATE_OVERRIDE_MALFORMED 0x4u

#define APPLE_BCM_WIFI_ARM_STATE_BEFORE_READ 0x0001u
#define APPLE_BCM_WIFI_ARM_STATE_AFTER_READ 0x0002u
/* The dynamic window genuinely moved: the windowed page no longer reads the
 * same word as the FIXED PCIe2 alias at BAR0+0x2000. Without this the other
 * words could be the PCIe2 core wearing the ARM core's name. */
#define APPLE_BCM_WIFI_ARM_STATE_BEFORE_WINDOWED 0x0004u
#define APPLE_BCM_WIFI_ARM_STATE_AFTER_WINDOWED 0x0008u
#define APPLE_BCM_WIFI_ARM_STATE_SKIPPED_NO_EDGE 0x8000u
/* ---- Added in 0.62.0.0 with the version-40 block. ----
 * The third sample, taken when the firmware-up wait GIVES UP. Without it the
 * record says what the CA7 looked like before and just after its release and
 * nothing about what it was doing when the boot was declared failed. */
#define APPLE_BCM_WIFI_ARM_STATE_TIMEOUT_READ 0x0010u
#define APPLE_BCM_WIFI_ARM_STATE_TIMEOUT_WINDOWED 0x0020u

/* Which of the three CA7 wrapper captures a call is taking. */
#define APPLE_BCM_WIFI_ARM_SLOT_BEFORE_RELEASE 0u
#define APPLE_BCM_WIFI_ARM_SLOT_AFTER_RELEASE 1u
#define APPLE_BCM_WIFI_ARM_SLOT_AT_TIMEOUT 2u

/* Which point in bring-up a BAR2 + RamBase liveness read was taken at. */
#define APPLE_BCM_WIFI_TCM_PROBE_AFTER_D0_EDGE 0x1u
#define APPLE_BCM_WIFI_TCM_PROBE_DOWNLOAD_ENTRY 0x2u
#define APPLE_BCM_WIFI_TCM_PROBE_AFTER_REEDGE 0x4u

/*
 * Route receipts for the power-domain samples. Zero is "the sample never
 * ran", which is why it is not spelled as a flag.
 */
#define APPLE_BCM_WIFI_POWER_DOMAIN_NOT_SAMPLED 0u
#define APPLE_BCM_WIFI_POWER_DOMAIN_CLK_CTL_OK 0x0001u
#define APPLE_BCM_WIFI_POWER_DOMAIN_PWR_CTL_OK 0x0002u
#define APPLE_BCM_WIFI_POWER_DOMAIN_CFG_OK 0x0004u
#define APPLE_BCM_WIFI_POWER_DOMAIN_ROUTE_FIXED 0x0100u
#define APPLE_BCM_WIFI_POWER_DOMAIN_ROUTE_WINDOWED 0x0200u
#define APPLE_BCM_WIFI_POWER_DOMAIN_NO_PCIE2 0x8000u

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct apple_bcm_wifi_start_telemetry_v1) == 4104u,
               "ABWT ABI size changed without a version bump");
/* Version 76 appends the D0-exit and BAR-gate receipt at 4040. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        d0_exit_count) == 4040u,
               "version 76 must APPEND at 4040, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        d0_exit_uptime_100ns) == 4064u,
               "the v76 uptime must be naturally aligned at 4064");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        reserved_v76_pad) == 4100u,
               "the v76 receipt must end at 4104");
/* Version 75 appends ADD_CIPHER_KEYS sequencing at 3976. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        key_requests_seen) == 3976u,
               "version 75 must APPEND at 3976, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        key_m3_completed_after_fw) == 4036u,
               "the v75 receipt must end at 4040");
/* Version 74 appends TX-status/DHCP correlation at 3920. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tx_status_total) == 3920u,
               "version 74 must APPEND at 3920, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        dhcp_tx_last_status) == 3968u,
               "the v74 receipt must end at 3972 before tail alignment");
/* Version 73 appends the Native-Wi-Fi frame-format receipt at 3872. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        native_wifi_frame_mode) == 3872u,
               "version 73 must APPEND at 3872, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        rx_last_layout_l2_length) == 3916u,
               "the v73 receipt must end at 3920");
/* Version 72 appends the TX topology receipt at 3856. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tx_peer_mode) == 3856u,
               "version 72 must APPEND at 3856, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        single_queue_connects) == 3868u,
               "the v72 receipt must end at 3872");
/* Version 71 appends the media/EAPOL/RX-acceptance receipt at 3696. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        media_transition_mode) == 3696u,
               "version 71 must APPEND at 3696, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        set_link_state_event_sequence) == 3728u,
               "the v71 media event sequence must be 8-aligned at 3728");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        first_eapol_fw_sequence) == 3776u,
               "the v71 first EAPOL sequence must be 8-aligned at 3776");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        pending_eapol_peak) == 3852u,
               "the v71 receipt must end with pending_eapol_peak at 3852");
/* Version 70 appends the association-request-frame experiment record at 3616
 * (end of v69). assoc_req_frame_mode is the first new field; assoc_req_frame_crc32
 * lands at 3648 (which pins the u16/u8 packing of the fixed-field + IE-flag block
 * above it); the record ends at 3696 with assoc_result_send_count, which is
 * 8-aligned so the struct carries no trailing pad. The record has no 64-bit
 * member of its own; the struct's 8-byte alignment comes from
 * firmware_event_sequence (v69). */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        assoc_req_frame_mode) == 3616u,
               "version 70 must APPEND at 3616, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        assoc_req_frame_crc32) == 3648u,
               "the v70 fixed-field/IE-flag block must pack to place crc32 at 3648");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        assoc_result_send_count) == 3692u,
               "assoc_result_send_count sits at 3692; the v70 record ends at 3696");
/* Version 69 appends the MLME serialization/quarantine record at 3176 (end of
 * v68). mlme_serialize_enabled is the first new field; firmware_event_sequence
 * is the record's sole 64-bit member and must land 8-aligned at 3280; the
 * 8-entry journal (8 x 40 = 320 bytes) starts at 3296 and ends the record at
 * 3616, which is 8-aligned so the struct carries no trailing pad. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        mlme_serialize_enabled) == 3176u,
               "version 69 must APPEND at 3176, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_event_sequence) == 3280u,
               "the v69 uint64 counter must be 8-aligned at 3280");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        mlme_journal) == 3296u,
               "the v69 MLME journal must start at 3296");
_Static_assert(sizeof(struct apple_bcm_wifi_mlme_journal_entry) == 40u,
               "an MLME journal entry must be exactly 40 bytes");
_Static_assert(sizeof(((struct apple_bcm_wifi_start_telemetry_v1 *)0)
                          ->mlme_journal) == 320u,
               "the v69 MLME journal must be 8 x 40 = 320 bytes");
/* Version 68 appends the DOT11_RESET/adapter-config MAC record at 3088 (end of
 * v67). The reset_transaction_id is the first new field; the record ends at
 * 3176 with connect_mac_generation, which lands 8-aligned so no trailing pad. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        reset_transaction_id) == 3088u,
               "version 68 must APPEND at 3088, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        connect_mac_generation) == 3172u,
               "connect_mac_generation sits at 3172; the v68 record ends at 3176");
/* Version 67 appends the connect-mechanism diagnostics at 3048 (end of v66). */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        connect_task_portid) == 3048u,
               "version 67 must APPEND at 3048, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        connect_step_mask) == 3080u,
               "connect_step_mask sits at 3080; the v67 record ends at 3088");
/* Version 66 appends at 3028 -- the v65 record's data ended there and the
 * 8-byte struct alignment left a 4-byte tail pad that wdi_refused_head now
 * occupies (the record is 8-aligned because it carries uint64 members). */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        wdi_refused_head) == 3028u,
               "version 66 must APPEND at 3028, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        wdi_refused_ring) == 3032u,
               "wdi_refused_ring[8] sits at 3032; the v66 record ends at 3048");
/* Version 64 must APPEND at 2856 (end of the v63 association trace). */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        link_state_gen_len) == 2856u,
               "version 64 must APPEND at 2856, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        link_state_raw) == 2860u,
               "link_state_raw sits at 2860; its 160 bytes end at 3020");
/* Version 65 must APPEND at 3020, reclaiming the v64 tail padding. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        get_statistics_served) == 3020u,
               "version 65 must APPEND at 3020, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        get_statistics_gen_status) == 3024u,
               "get_statistics_gen_status sits at 3024; v65 data ends 3028");
/* Version 63 must APPEND at 2832 (end of the v62 link-info trace). */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        assoc_result_gen_status) == 2832u,
               "version 63 must APPEND at 2832, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        assoc_resp_frame_len) == 2852u,
               "assoc_resp_frame_len closes the v63 record at 2856");
/* Version 61 must APPEND at 2800 (end of the v60 peer trace), never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        link_state_ind_sent) == 2800u,
               "version 61 must APPEND at 2800, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        dp_rx_delivered) == 2820u,
               "dp_rx_delivered closes the v61 record at 2824");
/* Version 62 must APPEND at 2824 (end of the v61 datapath trace). */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        link_info_channel) == 2824u,
               "version 62 must APPEND at 2824, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        link_info_band) == 2828u,
               "link_info_band closes the v62 record at 2832");
/* Version 60 must APPEND at 2792 (end of the v59 EAPOL trace), never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        peer_add_calls) == 2792u,
               "version 60 must APPEND at 2792, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        peer_remove_calls) == 2796u,
               "peer_remove_calls closes the v60 record at 2800");
/* Version 50 must APPEND at 2176, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        proto_negotiate_state) == 2176u,
               "version 50 must APPEND at 2176, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        join_fallback_taken) == 2192u,
               "join_fallback_taken is at 2192");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        adapter_state) == 2208u,
               "adapter_state is at 2208");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        chanspecs_status) == 2216u,
               "chanspecs_status is at 2216");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        phy_probe_state) == 2236u,
               "phy_probe_state is at 2236");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        station_caps_status) == 2260u,
               "station_caps_status closes the v50 record at 2264");
/* Version 51 must APPEND at 2264, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        clm_status) == 2264u,
               "version 51 must APPEND at 2264, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        clm_fw_status) == 2272u,
               "clm_fw_status closes the v51 fields at 2272");
/* Version 52 must APPEND at 2276, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        wdi_commands_seen) == 2276u,
               "version 52 must APPEND at 2276, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        wdi_ledger) == 2292u,
               "wdi_ledger[16] is at 2292 (v52 fields end at 2324)");
/* Version 53 must APPEND at 2324, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tx_queue_created) == 2324u,
               "version 53 must APPEND at 2324, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        adapter_start_status) == 2332u,
               "adapter_start_status closes the v53 record at 2336");
/* Version 54 must APPEND at 2336, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        event_mask_get_len) == 2336u,
               "version 54 must APPEND at 2336, never insert");
/* Version 55 must APPEND at 2344, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        event_get_fw_status) == 2344u,
               "version 55 must APPEND at 2344, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        event_path) == 2356u,
               "event_path closes the v55 record at 2360");
/* Version 56 must APPEND at 2360, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        scan_bss_ssid_len) == 2360u,
               "version 56 must APPEND at 2360, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        scan_bss_raw) == 2376u,
               "scan_bss_raw at 2376; v56 record closes at 2568");
/* Version 57 must APPEND at 2568, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        built_beacon_len) == 2568u,
               "version 57 must APPEND at 2568, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        built_beacon_raw) == 2572u,
               "built_beacon_raw at 2572; v57 record closes at 2640");
/* Version 49 must APPEND at 2144, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        download_route) == 2144u,
               "version 49 must APPEND at 2144, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        download_route_detail) == 2148u,
               "download_route_detail is at 2148");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        download_bytes) == 2152u,
               "download_bytes is at 2152");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        download_direct_bytes) == 2156u,
               "download_direct_bytes is at 2156");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        download_duration_ms) == 2160u,
               "download_duration_ms is at 2160");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        start_disposition) == 2164u,
               "start_disposition is at 2164");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        start_disposition_status) == 2168u,
               "start_disposition_status is at 2168");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        getver_fail_action) == 2172u,
               "getver_fail_action closes the v49 record at 2176");
/* Version 48 must APPEND at 2080, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        dma_idx_state) == 2080u,
               "version 48 must APPEND at 2080, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        dma_idx_sz) == 2084u,
               "dma_idx_sz is at 2084");
/* The four programmed hostaddrs are read as lo/hi pairs by offset. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        dma_idx_h2d_w_iova_lo) == 2088u,
               "dma_idx_h2d_w_iova_lo is at 2088");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        dma_idx_d2h_r_iova_hi) == 2116u,
               "dma_idx_d2h_r_iova_hi is at 2116");
/* The submit/timeout triples are the decision pair; pin both heads. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        dma_idx_h2d_ctl_widx_submit) == 2120u,
               "dma_idx_h2d_ctl_widx_submit is at 2120");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        dma_idx_h2d_ctl_widx_timeout) == 2132u,
               "dma_idx_h2d_ctl_widx_timeout is at 2132");
/* Version 47 must APPEND at 2000, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        ioctlresp_posted) == 2000u,
               "version 47 must APPEND at 2000, never insert");
/* The timeout snapshot is the decisive triple; pin it so the decoder's
 * by-offset read can never drift. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        getver_timeout_state) == 2064u,
               "getver_timeout_state must sit at 2064");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        d2h_ctl_dev_widx_at_timeout) == 2068u,
               "d2h_ctl_dev_widx_at_timeout must sit at 2068");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        h2d_ctl_dev_ridx_at_timeout) == 2072u,
               "h2d_ctl_dev_ridx_at_timeout must sit at 2072");
/* Version 46 must APPEND at 1960, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        attach_kind) == 1960u,
               "version 46 must APPEND at 1960, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        attach_ssreset_count) == 1964u,
               "attach_ssreset_count is at 1964");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        release_quiesce_state) == 1968u,
               "release_quiesce_state is at 1968");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        release_quiesce_status) == 1972u,
               "release_quiesce_status is at 1972");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        release_watchdog_state) == 1976u,
               "release_watchdog_state is at 1976");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        release_watchdog_ssreset_mask) == 1980u,
               "release_watchdog_ssreset_mask is at 1980");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        release_watchdog_intstatus_pre) == 1984u,
               "release_watchdog_intstatus_pre is at 1984");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        release_watchdog_intstatus_post) == 1988u,
               "release_watchdog_intstatus_post is at 1988");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        release_watchdog_mailboxint) == 1992u,
               "release_watchdog_mailboxint is at 1992");
/* Version 45 must APPEND at 1920, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        watchdog_reset_state) == 1920u,
               "version 45 must APPEND at 1920, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        watchdog_ssreset_mask) == 1924u,
               "watchdog_ssreset_mask is at 1924");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        watchdog_intstatus_pre) == 1928u,
               "watchdog_intstatus_pre is at 1928");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        watchdog_intstatus_post) == 1932u,
               "watchdog_intstatus_post is at 1932");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        watchdog_mailboxint) == 1936u,
               "watchdog_mailboxint is at 1936");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        mailbox_select_state) == 1940u,
               "mailbox_select_state is at 1940");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        mailbox_h2d_mb0) == 1944u,
               "mailbox_h2d_mb0 is at 1944");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        mailbox_h2d_mb1) == 1948u,
               "mailbox_h2d_mb1 is at 1948");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        host_cap_state) == 1952u,
               "host_cap_state is at 1952");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        host_cap_value) == 1956u,
               "host_cap_value is at 1956");
/* Version 44 must APPEND at 1656, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_seed_state) == 1656u,
               "version 44 must APPEND at 1656, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_seed_words) == 1664u,
               "firmware_seed_words is at 1664");
_Static_assert(sizeof(((struct apple_bcm_wifi_start_telemetry_v1 *)0)
                          ->firmware_seed_words) == 256u,
               "the seed is recorded in FULL: 0x100 bytes, the exact length "
               "handed to the trailer builder");
/* Version 43 must APPEND at 1640, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        download_entry_step) == 1640u,
               "version 43 must APPEND at 1640, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        download_entry_gate_page) == 1644u,
               "download_entry_gate_page is at 1644");
/* Version 42 must APPEND at 1624, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_backplane_gate_address_hi) == 1624u,
               "version 42 must APPEND at 1624, never insert");
/* Version 41 must APPEND at 1592, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_backplane_gate_state) == 1592u,
               "version 41 must APPEND at 1592, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_backplane_gate_sampled) == 1620u,
               "tcm_backplane_gate_sampled is at 1620");
/* Version 40 must APPEND at 1576, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        arm_ioctl_at_timeout) == 1576u,
               "version 40 must APPEND at 1576, never insert");
/* Version 39 must APPEND at 1560, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_wait_elapsed_100ns) == 1560u,
               "version 39 must APPEND at 1560, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_wait_timeout_ms) == 1568u,
               "firmware_wait_timeout_ms is at 1568");
/* Version 38 must APPEND at 1544, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_shared_flags) == 1544u,
               "version 38 must APPEND at 1544, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        host_ready_state) == 1552u,
               "host_ready_state is at 1552");
/* Version 37 must APPEND at 1528, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        publish_site_history_ext) == 1528u,
               "version 37 must APPEND at 1528, never insert");
/* The two halves must be CONTIGUOUS, because they are read as one sequence.
 * A compiler that padded between them would silently reorder the trace. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        publish_site_history_ext) ==
                   offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                            publish_site_history) +
                       APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT,
               "the publish history halves must be contiguous");
/* Version 36 must APPEND at 1512, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        publish_site_history) == 1512u,
               "version 36 must APPEND at 1512, never insert");
_Static_assert(sizeof(((struct apple_bcm_wifi_start_telemetry_v1 *)0)
                          ->publish_site_history) +
                       sizeof(((struct apple_bcm_wifi_start_telemetry_v1 *)0)
                                  ->publish_site_history_ext) ==
                   APPLE_BCM_WIFI_PUBLISH_HISTORY_DEPTH,
               "the publish history is read byte by byte; its depth is ABI");
/* Version 35 must APPEND at 1480, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        publish_count) == 1480u,
               "version 35 must APPEND at 1480, never insert");
/* publish_last_site is what makes every other field in the record readable:
 * it says which flush wrote this image, and therefore where the cut between
 * measured and unmeasured falls. Pin it. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        publish_last_site) == 1484u,
               "publish_last_site is at 1484");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        doorbell_attempts) == 1492u,
               "doorbell_attempts is at 1492");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        datapath_step) == 1500u,
               "datapath_step is at 1500");
/* Version 34 must APPEND at 1416, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        h2d_write_index_before) == 1416u,
               "version 34 must APPEND at 1416, never insert");
/* The msgbuf block is read field by field by hand from a registry hex dump,
 * so every offset in it is pinned, not just its first. A compiler that padded
 * anywhere inside would otherwise silently shift the discriminator. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        doorbell_address) == 1432u,
               "msgbuf: doorbell_address is at 1432");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        doorbell_writes) == 1440u,
               "msgbuf: doorbell_writes is at 1440");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        service_rings_messages) == 1448u,
               "msgbuf: service_rings_messages is at 1448");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        h2d_write_index_at_timeout) == 1468u,
               "msgbuf: h2d_write_index_at_timeout is at 1468");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        msgbuf_sampled) == 1476u,
               "msgbuf: msgbuf_sampled is at 1476");
/* Version 33 must APPEND at 1360, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        post_release_offsets) == 1360u,
               "version 33 must APPEND at 1360, never insert");
/* Version 32 must APPEND at 1344, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        download_step) == 1344u,
               "version 32 must APPEND at 1344, never insert");
/* Version 31 must APPEND at 1328, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        start_uptime_100ns) == 1328u,
               "version 31 must APPEND at 1328, never insert");
/* Version 30 must APPEND at 1296, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        arm_ioctl_before) == 1296u,
               "version 30 must APPEND at 1296, never insert");
/* Version 29 must APPEND at 1264, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_probe_attempted) == 1264u,
               "version 29 must APPEND at 1264, never insert");
/* Version 28 must APPEND at 1248, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_reedge_entered) == 1248u,
               "version 28 must APPEND at 1248, never insert");
/* Version 27 must APPEND at 1232, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        d0_sys_mem_reset_asserted) == 1232u,
               "version 27 must APPEND at 1232, never insert");
/* Version 26 must APPEND at 1152, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        clk_ctl_prepare) == 1152u,
               "version 26 must APPEND at 1152, never insert");
/* Version 25 must APPEND at 1128, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        d0_sys_mem_reinit_entered) == 1128u,
               "version 25 must APPEND at 1128, never insert");
/* Version 24 must APPEND at 1112, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        d0_entry_count) == 1112u,
               "version 24 must APPEND at 1112, never insert");
/* Version 23 must APPEND at 1096, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_native_size_value) == 1096u,
               "version 23 must APPEND at 1096, never insert");
/* Version 22 must APPEND at 1080, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_boot_interrupts_before) == 1080u,
               "version 22 must APPEND at 1080, never insert");
/* Version 21 must APPEND at 1064, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        sizing_quirk_level) == 1064u,
               "version 21 must APPEND at 1064, never insert");
/* Version 20 must APPEND at 1056, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_io_type) == 1056u,
               "version 20 must APPEND at 1056, never insert");
/* Version 19 must APPEND at 1048, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        sizing_quirk_precondition) == 1048u,
               "version 19 must APPEND at 1048, never insert");
/* Version 18 must APPEND at 912, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        erom_region_count) == 912u,
               "version 18 must APPEND at 912, never insert");
/* The raw sys_mem descriptor pairs are read by offset by the diag decoder,
 * and a two-dimensional array is the one construct a compiler could pad in
 * front of. Pin it. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        erom_sysmem_regions) == 956u,
               "the raw sys_mem descriptor block moved");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_backplane_sweep_pages) == 1020u,
               "the pre-write sweep block moved");
/* Version 17 must APPEND at 736, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        bar_config_indirect) == 736u,
               "version 17 must APPEND at 736, never insert");
/* The two eight-word blocks are read by offset by the diag decoder, and an
 * array is the one construct a compiler could pad in front of. Pin both. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        bar_config_ext) == 768u,
               "the extended-config copy of the BAR-config block moved");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_backend) == 844u,
               "the backplane-route block moved; the decoder reads it by "
               "offset");
/* Version 16 must APPEND at 704, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        teardown_stage) == 704u,
               "version 16 must APPEND at 704, never insert");
/* Version 15 must APPEND at 664, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_cfg_bar0_window1) == 664u,
               "version 15 must APPEND at 664, never insert");
/* Version 14 must APPEND at 600, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_granted_length) == 600u,
               "version 14 must APPEND at 600, never insert");
/* The one 64-bit field outside the header block. Pinned because a compiler
 * that inserted padding in front of it would silently move every field after
 * it, and the decoder reads them all by offset. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_first_write_address) == 624u,
               "tcm_first_write_address must sit at 624 with no padding in "
               "front of it");
/* Version 12 must APPEND at 576, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_sizing_quirk_enabled) == 576u,
               "version 12 must APPEND at 576, never insert");
/* Version 11 must APPEND at 568, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_bar2_config_before) == 568u,
               "version 11 must APPEND at 568, never insert");
/* Version 10 must APPEND at 560, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_aperture_probe_status) == 560u,
               "version 10 must APPEND at 560, never insert");
/* Version 9 must APPEND at 528, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_cfg_bar0_window2) == 528u,
               "version 9 must APPEND at 528, never insert");
/* Version 8 must APPEND at 496, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_bar2_window_before) == 496u,
               "version 8 must APPEND at 496, never insert");
/* Version 7 must APPEND at 480, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_mailbox_probe) == 480u,
               "version 7 must APPEND at 480, never insert");
/* Version 6 must APPEND at 440, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_liveness) == 440u,
               "version 6 must APPEND at 440, never insert");
/* Version 4 must APPEND at 256, never insert -- the same property v3 pins
 * at 184. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        sys_mem_core_revision) == 256u,
               "version 4 must APPEND at 256, never insert");
/* Version 5 must APPEND at 296, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_boot_path) == 296u,
               "version 5 must APPEND at 296, never insert");
/* The signed-boot verdict is read by offset by
 * the telemetry layout contract, so pin it the same way the sys_mem
 * block is pinned. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_vstatus) == 376u,
               "the verification-status block moved; the decoder reads it by "
               "offset");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        backplane_detail) == 164u,
               "backplane_detail must occupy version 1's reserved0 slot");
/* The append-only property, stated as an offset the compiler checks: version
 * 3's first field must start where version 2's record ended. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        ram_size_derived) == 184u,
               "version 3 must APPEND at 184, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        sys_mem_coreinfo) == 216u,
               "the sys_mem block moved; the decoder reads it by offset");
#endif

#endif
