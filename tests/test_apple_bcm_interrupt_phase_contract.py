# SPDX-License-Identifier: MIT
"""The interrupt-dependent bring-up phase contract.

KMDF connects a device's interrupts AFTER EvtDevicePrepareHardware and AFTER
EvtDeviceD0Entry, immediately before EvtDeviceD0EntryPostInterruptsEnabled:

    EvtDevicePrepareHardware
    EvtDeviceD0Entry
    <framework calls IoConnectInterruptEx for every WDFINTERRUPT>
    EvtInterruptEnable
    EvtDeviceD0EntryPostInterruptsEnabled

Both radios used to do their entire bring-up -- firmware boot, doorbells,
mailbox unmask, and every command that waits for an answer -- inside
EvtDevicePrepareHardware. With the interrupt provably not connected in that
window, those waits could ONLY ever complete by polling. That made every
"no MSI delivery within N ms; falling back to polling" line structural rather
than measured, and it meant a message-signaled interrupt could not have been
observed on this platform even if every other part of the stack were perfect.

These tests pin the split so it cannot silently regress. They are deliberately
structural (which function contains which call) rather than behavioural,
because the failure they guard against is a refactor that moves one wait back
across the boundary -- which no host test of behaviour would catch.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WIFI_C = ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.c"
BT_C = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.c"
WIFI_H = ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.h"
BT_H = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.h"
COMMON = ROOT / "drivers" / "AppleBcmCommon"
WIFI_BUILD = ROOT / "tools" / "internal" / "driver" / "build-apple-bcm-wifi-macos.sh"
BT_BUILD = ROOT / "tools" / "internal" / "driver" / "build-apple-bcm-bluetooth-macos.sh"


def strip_c_comments(source: str) -> str:
    """Drop /* */ and // comments.

    Structural tests match on tokens, and this file has now been broken three
    times by a COMMENT that mentions the very construct the test forbids --
    including comments written specifically to explain why the construct was
    removed. Prose about code must not be able to fail a test about code.
    """
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    return re.sub(r"//[^\n]*", "", source)


def function_body(source: str, name: str) -> str:
    """Return the brace-balanced body of the definition of `name`.

    Matches the definition, not a call or a forward declaration: the opening
    brace must follow the parameter list directly.
    """
    pattern = re.compile(r"\b" + re.escape(name) + r"\s*\(")
    for match in pattern.finditer(source):
        cursor = source.find("(", match.end() - 1)
        depth = 0
        for index in range(cursor, len(source)):
            if source[index] == "(":
                depth += 1
            elif source[index] == ")":
                depth -= 1
                if depth == 0:
                    cursor = index + 1
                    break
        tail = source[cursor:cursor + 200].lstrip()
        if not tail.startswith("{"):
            continue  # a declaration, not a definition
        start = source.index("{", cursor)
        depth = 0
        for index in range(start, len(source)):
            if source[index] == "{":
                depth += 1
            elif source[index] == "}":
                depth -= 1
                if depth == 0:
                    return source[start:index + 1]
    raise AssertionError(f"no definition of {name} found")


class CallbackRegistrationTests(unittest.TestCase):
    def test_both_radios_register_the_post_interrupts_callback(self):
        for path, callback in (
            (WIFI_C, "AppleBcmWifiEvtD0EntryPostInterruptsEnabled"),
            (BT_C, "AppleBcmBtEvtD0EntryPostInterruptsEnabled"),
        ):
            source = path.read_text()
            self.assertIn(
                "callbacks.EvtDeviceD0EntryPostInterruptsEnabled =",
                source,
                f"{path.name} must register a post-interrupts-enabled callback; "
                "without it there is no point in the driver's lifetime at which "
                "an interrupt is known to be connected",
            )
            self.assertIn(callback, source)

    def test_both_headers_declare_it_with_the_wdf_role_type(self):
        for path in (WIFI_H, BT_H):
            self.assertIn(
                "EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED",
                path.read_text(),
                f"{path.name} must declare the callback with its WDF role type "
                "so the signature cannot drift from what the framework calls",
            )


class WifiPhaseSplitTests(unittest.TestCase):
    def setUp(self):
        source = WIFI_C.read_text()
        self.prepare = strip_c_comments(
            function_body(source, "AppleBcmWifiEvtPrepareHardwarePhysical"))
        self.d0 = strip_c_comments(
            function_body(source, "AppleBcmWifiEvtD0Entry"))
        self.phase2 = function_body(source, "AppleBcmWifiStartInterruptDependentPhase")
        self.boot = function_body(
            source, "AppleBcmWifiBootFirmwareAfterInterruptConnect"
        )

    def test_prepare_hardware_never_starts_the_datapath(self):
        """Posting buffers, unmasking the mailbox and ringing host-ready are
        the moment the device may first signal. All three live in
        AppleBcmWifiHwStartDatapath and must not run before the connect."""
        self.assertNotIn("AppleBcmWifiHwStartDatapath", self.prepare)
        self.assertIn("AppleBcmWifiHwStartDatapath", self.phase2)

    def test_prepare_hardware_never_waits_for_a_firmware_answer(self):
        for call in ("AppleBcmWifiHwQueryFirmwareVersion", "APPLE_BCM_WIFI_C_UP"):
            self.assertNotIn(
                call,
                self.prepare,
                f"{call} waits on a firmware completion and must run with the "
                "interrupt connected, or the wait is a poll by construction",
            )
            self.assertIn(call, self.phase2)

    def test_firmware_release_and_rings_wait_for_interrupt_connect(self):
        """Firmware can signal boot by MSI, so CA7 release and every structure
        discovered from the running image belong after IoConnectInterruptEx."""
        for call in (
            "AppleBcmWifiHwDownloadFirmware",
            "AppleBcmWifiHwReadSharedInfo",
            "AppleBcmWifiHwInitRings",
        ):
            self.assertNotIn(call, self.prepare)
            self.assertIn(call, self.boot)
        self.assertIn("AppleBcmWifiBootFirmwareAfterInterruptConnect", self.phase2)

    def test_attach_reset_runs_in_d0_before_interrupt_connect(self):
        """The passive/watchdog/passive attach reset must follow the real
        device-power transition and precede pci.sys's interrupt connect."""
        self.assertNotIn("AppleBcmWifiHwSetPassive", self.prepare)
        self.assertIn("AppleBcmWifiHwSetPassive", self.d0)
        self.assertNotIn("AppleBcmWifiHwSetPassive", self.boot)
        self.assertIn("callbacks.EvtDeviceD0Entry =", WIFI_C.read_text())
        self.assertIn("AppleBcmWifiPublishTelemetry", self.d0)

        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        attach = function_body(hardware, "AppleBcmWifiHwSetPassive")
        first_passive = attach.index("AppleBcmWifiHwSetPassiveCores")
        watchdog = attach.index("AppleBcmWifiHwWatchdogReset")
        second_passive = attach.index(
            "AppleBcmWifiHwSetPassiveCores", first_passive + 1)
        sysmem_rearm = attach.index("AppleBcmWifiHwRearmSysMemDecoderForD0")
        raminfo = attach.index("AppleBcmWifiHwRefreshRamInfoAfterReset")
        self.assertLess(first_passive, watchdog)
        self.assertLess(watchdog, second_passive)
        self.assertLess(second_passive, sysmem_rearm)
        self.assertLess(sysmem_rearm, raminfo)

        rearm = function_body(
            hardware, "AppleBcmWifiHwRearmSysMemDecoderForD0")
        ca7_rearm = rearm.split("hw->SysMem.wrapper_address", 1)[1]
        self.assertNotIn("AppleBcmWifiCoreReset", ca7_rearm)
        self.assertNotIn("AppleBcmWifiCoreDisable", ca7_rearm)
        self.assertGreaterEqual(rearm.count("AppleBcmWifiReadCoreState"), 2)
        self.assertIn("APPLE_BCM_WIFI_AI_IOCTL_FGC |", rearm)
        self.assertNotIn("TcmRead", rearm)
        self.assertNotIn("TcmWrite", rearm)

    def test_the_sys_mem_reset_assert_is_unconditional(self):
        """MEASURED 2026-08-06 in m1n1: this core is found HELD IN RESET and
        the reset->up edge is what makes BAR2 decode. Windows inherits it
        already out of reset, so 0.39's "deassert only a reset that was
        already present" guard performed NO transition and still reported
        success. The assert must therefore not be conditional on the state
        Windows finds, and it must be proven to have landed."""
        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        rearm = function_body(
            hardware, "AppleBcmWifiHwRearmSysMemDecoderForD0")
        self.assertNotIn("if ((resetCtlPre & APPLE_BCM_WIFI_AI_RESET) != 0u)",
                         rearm,
                         "the pre-state must not gate the assert")
        assert_write = rearm.index("APPLE_BCM_WIFI_AI_RESET_CTL,\n"
                                   "        APPLE_BCM_WIFI_AI_RESET)")
        asserted = rearm.index("d0_sys_mem_reset_asserted")
        performed = rearm.index("d0_sys_mem_edge_performed", asserted)
        self.assertLess(assert_write, asserted,
                        "the assert must be read back before it is believed")
        self.assertLess(asserted, performed,
                        "the edge receipt must follow the assert receipt")

    def test_the_tcm_route_requires_the_measured_edge(self):
        """The direct BAR2 route's precondition is a completed, verified
        reset->up edge -- not arithmetic, not upstream precedent, and not a
        registry knob on its own."""
        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        probe = function_body(hardware, "AppleBcmWifiHwProbeTcmAperture")
        edge = probe.index("d0_sys_mem_edge_performed == 0u")
        proven = probe.index("hw->TcmDecodeProven = TRUE")
        self.assertLess(edge, proven)

    def test_tcm_offset_zero_is_never_passed_by_either_planner(self):
        """MEASURED 2026-08-06 with the aperture proven open: BAR2+0x000000
        and BAR2+0x100000 abort while 0x200000 upward returns SRAM. Offset 0
        is outside the decode, so upstream's unconditional
        write_tcm32(0, rstvec) must be refused, not exempted."""
        core = (ROOT / "drivers" / "AppleBcmWifi" /
                "AppleBcmWifiCore.c").read_text()
        for name in ("AppleBcmWifiPlanTcmAccess",
                     "AppleBcmWifiPlanTcmBackplaneAccess"):
            try:
                body = function_body(core, name)
            except ValueError:
                continue
            self.assertNotIn("Offset + Length <= "
                             "APPLE_BCM_WIFI_TCM_RESET_VECTOR_BYTES", body)
            self.assertNotIn("Offset + Length > "
                             "APPLE_BCM_WIFI_TCM_RESET_VECTOR_BYTES", body)

    def test_prepare_hardware_does_not_claim_completion(self):
        source = WIFI_C.read_text()
        wrapper = function_body(source, "AppleBcmWifiEvtPrepareHardware")
        self.assertIn(
            "context->SyntheticDevice",
            wrapper,
            "the physical path is only half done when PrepareHardware returns, "
            "so STAGE_COMPLETE may only be claimed for the synthetic transport",
        )

    def test_release_hardware_returns_the_dart_client(self):
        source = WIFI_C.read_text()
        release = function_body(source, "AppleBcmWifiEvtReleaseHardware")
        self.assertIn(
            "AppleBcmWifiReleaseDartClient",
            release,
            "leaving SID-1 mappings behind would strand PTEs for a device that "
            "is no longer driven, and the next start would then reject the "
            "carveout as a corrupt handoff",
        )
        self.assertIn("AppleBcmWifiHwStop", release)

    def test_power_domain_is_sampled_on_both_sides_of_the_attach_reset(self):
        """The clock/power-domain bank is only useful as a DIFFERENCE.

        A single reading of CLK_CTL/PWR_CTL proves nothing: the hypothesis is
        that the domain behind BAR2 is gated in the Windows state and not in
        the m1n1 live state. So the sample must bracket the attach reset --
        one before, one after -- and be taken again at the instant the
        aperture is either about to work or about to abort.
        """
        self.assertIn("APPLE_BCM_WIFI_POWER_SLOT_PREPARE", self.prepare)
        self.assertIn("APPLE_BCM_WIFI_POWER_SLOT_D0_PRE", self.d0)
        self.assertIn("APPLE_BCM_WIFI_POWER_SLOT_D0_POST", self.d0)
        pre = self.d0.index("APPLE_BCM_WIFI_POWER_SLOT_D0_PRE")
        reset = self.d0.index("AppleBcmWifiHwSetPassive")
        post = self.d0.index("APPLE_BCM_WIFI_POWER_SLOT_D0_POST")
        self.assertLess(pre, reset)
        self.assertLess(reset, post)

        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        sampler = function_body(hardware, "AppleBcmWifiHwSamplePowerDomain")
        self.assertIn("APPLE_BCM_WIFI_PCIE2_CLK_CTL", sampler)
        self.assertIn("APPLE_BCM_WIFI_PCIE2_PWR_CTL", sampler)
        self.assertIn("APPLE_BCM_WIFI_PCI_CFG_CLK_CTL_ST", sampler)
        # Read-only until a dead-vs-live difference is measured. A write here
        # would be one more untested reset choreography.
        for banned in ("Pcie2Write32", "AppleBcmWifiBackplaneWrite32",
                       "AppleBcmWifiConfigWrite32"):
            self.assertNotIn(banned, sampler)
        # Nothing in the sampler may touch BAR2; that is the aperture under
        # suspicion and the whole point is to observe it without provoking it.
        for banned in ("TcmRead", "TcmWrite", "Context->Bar2"):
            self.assertNotIn(banned, sampler)

    def test_a_flushed_record_precedes_the_first_tcm_transaction(self):
        """MEASURED 2026-08-06: a record that stopped at stage 9 with
        tcm_gate NOT_REACHED could not distinguish "the download never ran"
        from "the download ran and the machine died in it", because nothing
        published between AppleBcmWifiHwRecordTcmPlan() and the first BAR2
        access. Pin the flush that closes that window."""
        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        download = function_body(hardware, "AppleBcmWifiHwDownloadFirmware")
        marker = download.index("APPLE_BCM_WIFI_DOWNLOAD_ARMED")
        publish = download.index("AppleBcmWifiHwPublishTelemetryAtSite", marker)
        sample = download.index("APPLE_BCM_WIFI_POWER_SLOT_PREDOWNLOAD")
        copy = download.index("TcmCopyIn(Context, hw->RamBase")
        self.assertLess(sample, marker)
        self.assertLess(marker, publish)
        self.assertLess(publish, copy,
                        "the flush must precede the first BAR2 transaction, "
                        "or a fault erases the evidence it exists to leave")

    def test_the_direct_bar2_route_refuses_readably(self):
        """MEASURED 2026-08-06: asserting TcmDecodeProven from arithmetic made
        every boot end in an external abort inside HwRead32(), with the guest
        hung at the hypervisor before SSH came up -- an experiment that
        destroys its own instrumentation.

        The assertion is now conditioned on the measured sys_mem edge, and
        every refusal path must flush a record BEFORE it gives up, so a boot
        that refuses still returns its measurement instead of costing a boot
        for nothing."""
        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        probe = function_body(hardware, "AppleBcmWifiHwProbeTcmAperture")
        self.assertEqual(probe.count("hw->TcmDecodeProven = TRUE"), 1)
        sample = probe.index("APPLE_BCM_WIFI_POWER_SLOT_PREDOWNLOAD")
        flush = probe.index("AppleBcmWifiHwPublishTelemetryAtSite")
        proven = probe.index("hw->TcmDecodeProven = TRUE")
        self.assertLess(sample, flush,
                        "the power-domain sample must be in the record the "
                        "refusal flushes")
        self.assertLess(flush, proven,
                        "a refused boot must have flushed its record")
        self.assertIn("APPLE_BCM_WIFI_TCM_GATE_DIRECT_NOT_ARMED", probe)
        self.assertIn("return STATUS_DEVICE_NOT_READY", probe)
        # The knob survives only as an explicit opt-OUT. Its default is now 1
        # because the edge is measured; a default of 0 would mean the driver
        # could never work without hand-editing the registry.
        self.assertIn("APPLE_BCM_WIFI_REG_TCM_DIRECT_ARMED, 1u", probe)

    def test_the_bar2_config_writeback_is_never_issued(self):
        """The REG_BAR2_CONFIG (0x4E0) write-back is READ-ONLY now.

        It was falsified as unnecessary three independent ways, and MEASURED
        2026-08-06 (0.41, generation 26) it is the only write to a
        BAR2-decode register anywhere between the sys_mem edge and the first
        TCM access -- the gap in which the aperture is opened and closed
        again. The read stays because its value is real telemetry; the write
        does not get to stay on the strength of an upstream comment.
        """
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        sizing = strip_c_comments(
            function_body(source, "AppleBcmWifiHwSizeNativeTcmAperture"))

        # Exactly one CONFIGDATA touch: the read. A second would be the
        # write-back coming back.
        self.assertEqual(
            sizing.count("pageOffset + APPLE_BCM_WIFI_PCIE2_CONFIGDATA"), 1,
            "CONFIGDATA must be touched exactly once, and it must be a read")
        read_at = sizing.index("pageOffset + APPLE_BCM_WIFI_PCIE2_CONFIGDATA")
        # The call spans two lines, so look back far enough to catch the
        # opening token rather than just the current line.
        self.assertIn("HwRead32", sizing[max(0, read_at - 120):read_at],
                      "the surviving CONFIGDATA access must be the read")
        # Exactly one store survives in the whole function: CONFIGADDR.
        self.assertEqual(sizing.count("HwWrite32"), 1)
        self.assertIn("APPLE_BCM_WIFI_PCIE2_CONFIGADDR",
                      sizing[sizing.index("HwWrite32"):])
        self.assertIn("APPLE_BCM_WIFI_PCIE2_CFGREG_BAR2_CONFIG", sizing)
        self.assertIn("tcm_native_size_applied = 0u", sizing,
                      "the record must not claim a write-back that no "
                      "longer happens")

    def test_the_bisection_probe_flushes_before_it_reads(self):
        """The probe read IS the instruction that kills the machine. Its only
        value is that the record naming it is already on disk when it issues,
        so a boot that dies inside a probe says which probe. Stamp, flush,
        THEN read -- any other order loses the measurement."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        probe = strip_c_comments(
            function_body(source, "AppleBcmWifiHwProbeTcmRamBase"))
        attempted = probe.index("tcm_probe_attempted |= Slot")
        flush = probe.index("AppleBcmWifiHwPublishTelemetryAtSite", attempted)
        read = probe.index("HwRead32(Context, Context->Bar2", flush)
        succeeded = probe.index("tcm_probe_succeeded |= Slot", read)
        self.assertLess(attempted, flush)
        self.assertLess(flush, read,
                        "the record must be flushed BEFORE the dangerous read")
        self.assertLess(read, succeeded,
                        "success may only be claimed after the read returns")
        # It must bound its own access: the planner gate is not armed this
        # early, so the bounds check cannot be delegated.
        self.assertIn("Context->Bar2Length", probe)
        # It must be OPT-IN, on its own knob, defaulting off. MEASURED
        # 2026-08-06: riding on TcmDirectArmed (default 1) fired the
        # AFTER_D0_EDGE slot inside EvtDeviceD0Entry on every armed start, and
        # on a cold boot that read ends the boot at stage 9 before the TCM
        # gate is even reached. A probe that can kill the machine is default-on
        # only while it is the primary question.
        # Whitespace-collapsed: the call wraps across lines.
        flat = " ".join(probe.split())
        self.assertIn("APPLE_BCM_WIFI_REG_TCM_PROBE_ARMED, 0u) & Slot", flat,
                      "the knob is a per-slot bitmask: slot 0x1 is measured to "
                      "fault warm AND cold, so arming the useful slots must "
                      "not require arming the one that ends the boot")
        self.assertNotIn("APPLE_BCM_WIFI_REG_TCM_DIRECT_ARMED", flat)

    def test_the_probe_brackets_both_candidate_intervals(self):
        """Three points, or the bisection does not bisect: immediately after
        each edge, and once after the interrupt connect."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        passive = function_body(source, "AppleBcmWifiHwSetPassive")
        download = function_body(source, "AppleBcmWifiHwDownloadFirmware")

        # After the D0 edge, before RefreshRamInfoAfterReset touches the
        # backplane.
        edge = passive.index("AppleBcmWifiHwRearmSysMemDecoderForD0")
        probe = passive.index("APPLE_BCM_WIFI_TCM_PROBE_AFTER_D0_EDGE", edge)
        refresh = passive.index("AppleBcmWifiHwRefreshRamInfoAfterReset", edge)
        self.assertLess(edge, probe)
        self.assertLess(probe, refresh)

        self.assertIn("APPLE_BCM_WIFI_TCM_PROBE_DOWNLOAD_ENTRY", download)
        self.assertIn("APPLE_BCM_WIFI_TCM_PROBE_AFTER_REEDGE", download)
        entry = download.index("APPLE_BCM_WIFI_TCM_PROBE_DOWNLOAD_ENTRY")
        reedge = download.index("APPLE_BCM_WIFI_TCM_PROBE_AFTER_REEDGE")
        copy = download.index("TcmCopyIn(Context, hw->RamBase")
        self.assertLess(entry, reedge)
        self.assertLess(reedge, copy)

    def test_the_arm_core_state_is_captured_either_side_of_the_release(self):
        """MEASURED 2026-08-06 in m1n1: the CA7 wrapper answers from cold
        (IOCTL 0, RESET_CTL 1) and is INDEPENDENT of sys_mem -- the edge that
        opens BAR2 leaves it in reset. So the 0.20.0.0 sentinel is retired and
        the real state is read either side of the release, because "CoreReset
        returned success" and "the core is running" are different claims."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        stripped = strip_c_comments(source)
        self.assertNotIn("firmware_arm_ioctl_post = 0xffffffffu", stripped,
                         "the not-attempted sentinel must not be re-stamped")

        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        # 0.62 replaced the BOOLEAN with a three-valued slot, because the
        # wrapper is now read a third time when the wait gives up.
        before = download.index("APPLE_BCM_WIFI_ARM_SLOT_BEFORE_RELEASE")
        reset = download.index("AppleBcmWifiCoreReset(Context, hw->ArmCore", before)
        after = download.index("APPLE_BCM_WIFI_ARM_SLOT_AFTER_RELEASE", reset)
        self.assertLess(before, reset)
        self.assertLess(reset, after)

        capture = strip_c_comments(
            function_body(source, "AppleBcmWifiHwCaptureArmCoreState"))
        # The window must be proven to have moved, or the values are some
        # other core's registers wearing the ARM core's name. Until 0.63 that
        # proof was an MMIO cross-check whose windowed half was a RAW,
        # UNGUARDED read at BAR0 offset 0 -- which is not an implemented
        # register on the AI wrapper page the window points at by then. It
        # decoded by luck until an unrelated recompile moved it, then took the
        # guest down with ESR 0x92000010, FAR = BAR0 + 0.
        #
        # AppleBcmWifiWindowedPrepare() already proves it, and proves it
        # better: it writes config-0x80 and reads the register BACK, refusing
        # unless the readback matches. Reaching the receipt at all means both
        # BackplaneRead32 calls succeeded through it.
        self.assertIn("AppleBcmWifiBackplaneRead32", capture,
                      "the wrapper reads must go through the window-verifying "
                      "route, which is what licenses the receipt")
        self.assertIn("APPLE_BCM_WIFI_ARM_STATE_BEFORE_WINDOWED", capture)
        self.assertIn("APPLE_BCM_WIFI_ARM_STATE_AFTER_WINDOWED", capture)
        # Same edge discipline as every other BAR0-window access.
        self.assertIn("APPLE_BCM_WIFI_ARM_STATE_SKIPPED_NO_EDGE", capture)
        # Read-only: releasing the core is the caller's job, not the probe's.
        for banned in ("AppleBcmWifiBackplaneWrite32", "AppleBcmWifiCoreReset",
                       "HwWrite32"):
            self.assertNotIn(banned, capture)

    def test_the_backplane_tcm_route_has_a_second_gate(self):
        """MEASURED 2026-08-06, disassembled from the shipped 0.63 binary:
        ELR = module+0x12118 (HwRead32's load), x30 = module+0x1DA7C
        (TcmBackplaneCopyOut's HwRead32(Bar0, page+index)), x1 = 0,
        ESR 0x92000010, FAR = BAR0+0. An ordinary windowed TCM READ of SRAM
        the endpoint does not back.

        TcmBackplaneChunk runs the planner and refuses on IRQL and the latched
        window -- the FIRST gate, everything decidable by arithmetic. This
        file's own doctrine says the arithmetic is necessary and not
        sufficient. BAR2 has a second gate; the backplane route had none, so
        it relocated BAR2's abort rather than avoiding it.

        The proof must have NO faulting step: posted write (no completion, no
        abort) plus config-space reads (root-complex terminated)."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        # 0.65 split the per-address sequence into TcmBackplaneProbeOneEnd so
        # both ends of the range get their own proof and their own record.
        gate = strip_c_comments(
            function_body(source, "TcmBackplaneProbeOneEnd"))

        # Config space before and after -- neither can fault.
        pre = gate.index("APPLE_BCM_WIFI_TCM_GATE_STATUS_PRE_READ")
        written = gate.index("APPLE_BCM_WIFI_TCM_GATE_PROBE_WRITTEN", pre)
        post = gate.index("APPLE_BCM_WIFI_TCM_GATE_STATUS_POST_READ", written)
        readback = gate.index("APPLE_BCM_WIFI_TCM_GATE_READBACK_TAKEN", post)
        matched = gate.index("APPLE_BCM_WIFI_TCM_GATE_READBACK_MATCHED",
                             readback)
        self.assertLess(pre, written,
                        "the baseline status is read before the probe")
        self.assertLess(written, post)
        self.assertLess(post, readback,
                        "the abort check must precede the read-back -- the "
                        "read is the step that can kill the machine")
        self.assertLess(readback, matched,
                        "the match verdict comes last, after every rung "
                        "below it")

        # A WRITE RETURNING SUCCESS IS NOT ACCEPTANCE. Both writes are read
        # back: the W1C of the error bits, and the probe itself.
        self.assertIn("APPLE_BCM_WIFI_TCM_GATE_ERRORS_CLEARED", gate)
        self.assertIn("readback != probeValue", gate,
                      "the probe write must be read back and compared")

        # The probe is a POSTED write. A read here would defeat the purpose.
        probe_region = gate[gate.index("APPLE_BCM_WIFI_TCM_GATE_ERRORS_CLEARED"):post]
        self.assertIn("HwWrite32", probe_region)
        self.assertNotIn("HwRead32", probe_region,
                         "nothing between clearing the status and checking it "
                         "may issue a read that could abort")

        # READS are gated; posted writes cannot abort and are left alone.
        copyout = strip_c_comments(function_body(source, "TcmBackplaneCopyOut"))
        copyin = strip_c_comments(function_body(source, "TcmBackplaneCopyIn"))
        self.assertIn("TcmBackplaneProveDecode", copyout,
                      "the copy-OUT is what faulted and what must refuse")
        self.assertNotIn("TcmBackplaneProveDecode", copyin,
                         "posted writes cannot abort; gating the copy-IN "
                         "would disable the route that carries the image for "
                         "no safety gain")

        # Fail closed, and say so rather than leaving it inferred.
        refuse = copyout.index("TcmBackplaneProveDecode")
        self.assertIn("return FALSE", copyout[refuse:refuse + 400])
        self.assertIn("APPLE_BCM_WIFI_TCM_GATE_REFUSED", copyout)
        self.assertIn("tcm_backplane_gate_refusals", copyout)

        # One attempt per start: a failed probe must not become a write storm.
        self.assertIn("APPLE_BCM_WIFI_TCM_GATE_ATTEMPTED",
                      strip_c_comments(
                          function_body(source, "TcmBackplaneProveDecode")))

    def test_the_gate_proves_both_ends_and_runs_before_the_image_copy(self):
        """MEASURED 2026-08-06 in m1n1 (0.41): the aperture is live from
        RamBase upward and DEAD BELOW IT even when fully open. The endpoint
        backs some addresses and not others, so a one-address proof cannot
        license a range. Two captures of the same bugcheck said it from the
        other side -- x1 = 0, then x1 = 0xffc, same caller, same abort.

        And the proof has to be taken BEFORE the image copy: at the first
        CopyOut, RamBase already holds the entry vector, so a posted write
        there would corrupt the very thing the read-back verifies."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        prove = strip_c_comments(
            function_body(source, "TcmBackplaneProveDecode"))

        # Both ends, low first, and PROVEN only after both.
        low = prove.index("TcmBackplaneProbeOneEnd(Context, hw->RamBase, FALSE)")
        high = prove.index("TRUE)", low)
        proven = prove.index("APPLE_BCM_WIFI_TCM_GATE_PROVEN", high)
        self.assertLess(low, high, "the low end is probed first")
        self.assertLess(high, proven,
                        "PROVEN is set only after BOTH ends succeeded")
        # Each end must be able to fail the whole gate.
        self.assertEqual(prove.count("return FALSE"), 4,
                         "an unprovable end refuses the gate outright")

        # Per-end recording: a proof that cannot say WHERE it proved is the
        # phantom this gate exists to avoid.
        one = strip_c_comments(
            function_body(source, "TcmBackplaneProbeOneEnd"))
        self.assertIn("tcm_backplane_gate_address_hi", one)
        self.assertIn("tcm_backplane_gate_status_post_hi", one)
        self.assertIn("tcm_backplane_gate_readback_hi", one)
        # A single end may never set PROVEN by itself.
        self.assertNotIn("APPLE_BCM_WIFI_TCM_GATE_PROVEN", one,
                         "only the two-ended prover sets PROVEN")

        # It runs at download entry, ahead of the copy.
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        early = download.index("TcmBackplaneProveDecode")
        copyin = download.index("TcmCopyIn(Context, hw->RamBase", early)
        self.assertLess(early, copyin,
                        "the probe must precede the image copy, which is the "
                        "only point where writing RamBase is harmless")
        self.assertIn("APPLE_BCM_WIFI_TCM_GATE_EARLY", download)

        # The copy itself is NOT gated: posted writes cannot abort, so
        # refusing the download would trade a survivable diagnostic for a
        # lost capability.
        window = download[early:copyin]
        self.assertNotIn("return STATUS", window,
                         "a failed probe withholds READS, not the download")

    def test_no_raw_unguarded_bar0_read_at_offset_zero(self):
        """MEASURED 2026-08-06: ESR 0x92000010 EC 0x24 DABORT_LOWER, an
        EXTERNAL ABORT, FAR = BAR0 + 0, x1 = 0, x8 == x0 -- HwRead32(Bar0, 0)
        exactly. That is the cold-BAR0 family the audit recorded at +0x11084
        and believed retired. It did not regress: it was never safe, only
        lucky, and an unrelated recompile moved it far enough to stop being
        lucky. Same instruction-drift signature the audit documented as
        0x11c78 -> 0x11c98 -> 0x11e2c -> 0x11e30.

        Offset 0 of a windowed backplane page is not an implemented register
        on every core the window can point at, and it took the guest down --
        a six-minute WinPE recovery instead of a ninety-second cycle.

        Every BAR0 read must either go through AppleBcmWifiWindowedPrepare()
        (which verifies the window by config readback) or be bounds-checked
        against Bar0Length. A literal offset of 0 is neither."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        stripped = strip_c_comments(source)

        for banned in ("HwRead32(Context->Bar0, 0u)",
                       "HwRead32(Context->Bar0, 0)",
                       "HwWrite32(Context->Bar0, 0u",
                       "HwWrite32(Context->Bar0, 0,"):
            self.assertNotIn(banned, stripped,
                             "a raw BAR0 access at offset 0 aborts on any "
                             "core whose page does not implement it")

    def test_the_first_write_receipt_is_actually_written(self):
        """MEASURED 2026-08-06: tcm_first_write_performed had been declared,
        documented and cleared since v9, and NOTHING ever set it to 1. It read
        0 on every record ever taken, and was then read as proof the copy had
        not started. A receipt with no setter is worse than no receipt."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        stripped = strip_c_comments(source)
        self.assertIn("tcm_first_write_performed = 1u", stripped,
                      "the receipt must have a setter, not just a clearer")

        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        copy = download.index("TcmCopyIn(Context, hw->RamBase")
        stamp = download.index("tcm_first_write_performed = 1u", copy)
        flush = download.index("AppleBcmWifiHwPublishTelemetryAtSite", stamp)
        readback = download.index("TcmRead32", flush)
        self.assertLess(copy, stamp,
                        "the receipt may only be claimed once the copy returned")
        self.assertLess(stamp, flush)
        self.assertLess(flush, readback,
                        "and it must be on disk before the read-back, which is "
                        "the instruction that ends the machine")

    def test_the_download_publishes_its_progress(self):
        """MEASURED 2026-08-06, 0.48 gen 57: the backplane route carried the
        whole image and the record still could not say what happened next,
        because the last publish sat 316 lines before the function's end. Every
        step after the copy must stamp and flush, or a failure downstream is
        indistinguishable from one that never got there -- the same trap
        tcm_first_write_performed set one stage up."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        marker = strip_c_comments(
            function_body(source, "AppleBcmWifiHwMarkDownloadStep"))
        stamp = marker.index("download_step = Step")
        flush = marker.index("AppleBcmWifiHwPublishTelemetryAtSite", stamp)
        self.assertLess(stamp, flush, "stamp then flush, never the reverse")

        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        order = [
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_IMAGE_COPIED",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_READBACK_VERIFIED",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_TRAILER_BUILT",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_CA7_RELEASE_ISSUED",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_WAIT_ENTERED",
        ]
        at = [download.index(name) for name in order]
        self.assertEqual(at, sorted(at),
                         "the markers must appear in bring-up order")
        # The read-back failure path carries the whole diagnosis; it must not
        # depend on a caller publishing later.
        self.assertIn("APPLE_BCM_WIFI_SIGNED_STEP_IMAGE_NOT_RESIDENT", download)
        fail = download.index("APPLE_BCM_WIFI_SIGNED_STEP_IMAGE_NOT_RESIDENT")
        publish = download.index("AppleBcmWifiHwPublishTelemetryAtSite", fail)
        status = download.index("status = STATUS_DEVICE_NOT_READY", publish)
        leave = download.index("goto cleanup", status)
        cleanup = download.index("cleanup:", leave)
        self.assertLess(
            publish, status,
            "the diagnostic must be durable before the failure is selected")
        self.assertLess(status, leave)
        self.assertLess(leave, cleanup)
        self.assertIn("return status", download[cleanup:],
                      "the shared cleanup must preserve the selected failure")

    def test_sram_is_sampled_either_side_of_the_ca7_release(self):
        """MEASURED 2026-08-06, 0.49 gen 66: image verified in SRAM, CA7
        released with CPUHALT cleared, a full minute of waiting, and the
        shared-info word never moved -- with the guest alive throughout. The
        record could not say whether the core was running and writing
        elsewhere or had never started, and those need different fixes."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        before = download.index("AppleBcmWifiHwSamplePostRelease(Context, FALSE)")
        release = download.index("AppleBcmWifiCoreReset(Context, hw->ArmCore",
                                 before)
        after = download.index("AppleBcmWifiHwSamplePostRelease(Context, TRUE)",
                               release)
        self.assertLess(before, release,
                        "the baseline must precede the release")
        self.assertLess(release, after)

        sample = strip_c_comments(
            function_body(source, "AppleBcmWifiHwSamplePostRelease"))
        # Route-following on CA7: the only direct BAR2 read is strictly gated on
        # non-CA7 BCM4378 (!hw->ArmIsCa7 && APPLE_BCM_WIFI_CHIP_ID_4378).
        self.assertIn("TcmRead32", sample)
        ca7_sample = sample.split("} else {", 1)[1]
        self.assertNotIn("HwRead32(Context, Context->Bar2", ca7_sample)
        # A refused read must not be recorded as a zero.
        self.assertIn("continue", sample)
        self.assertIn("post_release_changed |=", sample)

    def test_the_firmware_wait_is_measured_and_its_timeout_recorded(self):
        """PHANTOM #12. Of ~380 fields across five fully-diffed cold boots,
        firmware_wait_ms was the ONLY non-outcome field separating success
        from failure -- and it is FW_SETTLE_MS + iterations *
        FW_POLL_INTERVAL_MS, not a clock. Every success reads exactly 1000, so
        a repeated-boot run measuring firmware start-up time would produce a
        constant.

        And FwUpTimeoutMs was read into a local and never recorded, so a
        60000 ms retest whose record shows a failure could not be told from
        one where the knob never took effect."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))

        # The clock starts before the settle and stops after the loop.
        start = download.index("waitStart100ns = KeQueryInterruptTime()")
        settle = download.index("AppleBcmWifiStallMs(APPLE_BCM_WIFI_FW_SETTLE_MS)",
                                start)
        stop = download.index("firmware_wait_elapsed_100ns", settle)
        derived = download.index("firmware_wait_ms", stop)
        self.assertLess(start, settle,
                        "the clock must include the settle, which is part of "
                        "the wait the caller experiences")
        self.assertLess(settle, stop)
        self.assertLess(stop, derived,
                        "the measured value is taken before the derived one "
                        "is recomputed from it")

        # The timeout actually in force is recorded, not just logged.
        self.assertIn("firmware_wait_timeout_ms", download)
        knob = download.index("APPLE_BCM_WIFI_REG_FW_UP_TIMEOUT")
        record = download.index("firmware_wait_timeout_ms", knob)
        attempts = download.index("attempts = timeoutMs", knob)
        self.assertLess(attempts, record,
                        "record the clamped value that produced attempts, "
                        "not the raw one read from the registry")

    def test_the_timeout_diagnostics_run_before_every_timeout_verdict(self):
        """PHANTOM #10, and a REACHABILITY phantom rather than a value one.

        The verification-area read and the post-release SRAM diff used to sit
        BELOW three `goto cleanup` branches. Every one fires only on
        `attempt >= attempts` -- the timeout -- so the two reads that exist
        specifically to explain a timeout were unreachable on the timeout path
        and reachable only when there was nothing to explain.

        MEASURED 2026-08-06, gens 97 and 98: post_release_sampled came back 1,
        BEFORE_TAKEN alone. The gate passes unconditionally on the backplane
        route, so nothing skipped the block -- execution never reached it.
        firmware_vstatus reading zeros and post_release_changed reading 0 were
        UNREAD on both runs.

        The SRAM diff is the one measurement that says whether the CA7
        executed at all after a release we can prove landed. Losing it on
        exactly the runs that fail is losing it entirely."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))

        # The CA7 wrapper is read a THIRD time when the wait gives up -- the
        # only sample that can tell a core still executing and stuck from one
        # a fault or watchdog pulled back into reset. Both other samples
        # happen before the CA7 has done anything.
        arm = download.index("APPLE_BCM_WIFI_ARM_SLOT_AT_TIMEOUT")
        first_verdict = min(
            match.start() for match in
            re.finditer(r"if \(attempt >= attempts", download))
        self.assertLess(arm, first_verdict,
                        "the timeout CA7 capture must precede every timeout "
                        "verdict, like the other timeout diagnostics")

        sample = download.index("AppleBcmWifiHwSamplePostRelease(Context, TRUE)")
        verdict = download.index("AppleBcmWifiReadVerificationStatus")
        self.assertLess(verdict, sample,
                        "the verdict area is read before the SRAM diff")

        # Every timeout VERDICT must come after both reads. The predicate also
        # appears in the firmware_wait_ms arithmetic, so match the branch:
        # `if (attempt >= attempts`, each of which ends in goto cleanup.
        branches = [match.start() for match in
                    re.finditer(r"if \(attempt >= attempts", download)]
        self.assertTrue(branches, "the timeout branches must still exist")
        self.assertLess(sample, min(branches),
                        "the diagnostics must precede every timeout verdict, "
                        "or they are unreachable on the only path that needs "
                        "them")
        # Each of those branches records a verdict and stops the boot, so for
        # whichever one fires, "after" would have meant "never".
        for start in branches:
            self.assertIn("firmware_signed_step", download[start:start + 1400],
                          "each timeout branch records its own verdict, which "
                          "is why the diagnostics cannot sit below them")

        # And the wait's own receipts must be stamped before them too, so a
        # record cut short still says how long it waited.
        wait_ms = download.index("firmware_wait_ms")
        self.assertLess(wait_ms, sample)

    def test_the_no_completion_branch_is_actually_backend_scoped(self):
        """Its comment has said since 0.52 that on the backplane backend a
        timeout with no mailbox indication is NOT "no completion signal" --
        and the condition tested `attempt >= attempts &&
        boot_interrupt_observed == 0` with no backend term at all.

        NO MSI HAS EVER BEEN DELIVERED ON THIS PLATFORM, so
        boot_interrupt_observed is 0 on every boot and the branch was
        equivalent to `attempt >= attempts`: it swallowed every timeout on
        every backend. Prose about the code is not the code."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))

        branch = download.index("firmware_boot_interrupt_observed == 0u")
        opening = download.index("{", branch)
        condition = download[branch:opening]
        self.assertIn("APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE", condition,
                      "the no-completion-signal verdict must not apply to a "
                      "backend whose poll reads the word directly")

    def test_the_verdict_read_is_not_gated_on_a_route_it_does_not_use(self):
        """MEASURED 2026-08-06, 0.50 gen 67: post_release_sampled came back 0,
        so AppleBcmWifiReadVerificationStatus() never ran either -- and
        firmware_vstatus reading forty zero bytes was UNREAD, not the
        bootloader's silence. The gate protects BAR2; the backplane route
        issues no BAR2 transaction and is self-protecting, so it must not be
        held behind it. And the record must say which reads were attempted."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        gate = download.index("AppleBcmWifiReadVerificationStatus")
        window = download[max(0, gate - 400):gate]
        self.assertIn("APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE", window,
                      "the backplane route must not be held behind the BAR2 "
                      "liveness gate")
        reader = strip_c_comments(
            function_body(source, "AppleBcmWifiReadVerificationStatus"))
        copied = reader.index("TcmCopyOut")
        receipt = reader.index("APPLE_BCM_WIFI_POST_RELEASE_VSTATUS_READ")
        self.assertLess(copied, receipt,
                      "the record must distinguish an unread verdict area "
                      "from a zero one")

    def test_the_firmware_poll_does_not_wait_on_an_msi(self):
        """MEASURED: no MSI has ever been delivered on this platform --
        InterruptCount is 0 in every record ever taken, for both functions of
        the die, and Bluetooth works only because a poll timer drains its
        ring. Gating the top-of-RAM read on a boot interrupt meant the loop
        spun its whole timeout without ever reading the word it exists to
        watch, then reported that the firmware published nothing.

        brcmfmac polls this word on a timer (pcie.c:2109-2118). The MSI is an
        observation, not a precondition."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        # The old shape: bail out of the iteration when no interrupt arrived.
        self.assertNotIn("if (bootInterruptsAfter <= bootInterruptsBefore) {",
                         download,
                         "the poll must not skip its read when no MSI came")
        observe = download.index("bootInterruptsAfter > bootInterruptsBefore")
        probe = download.index("AppleBcmWifiHwProbeLiveness", observe)
        read = download.index("TcmRead32(Context, sharedAddressWordOffset",
                              probe)
        self.assertLess(observe, probe)
        self.assertLess(probe, read,
                        "liveness must be probed before the read it guards")

    def test_the_edge_is_repeated_with_zero_gap_before_the_copy(self):
        """MEASURED 2026-08-06 (0.41, generation 26): the D0Entry edge
        completed and verified, all 23 sys_mem banks read back, the window
        was derived and decode proven -- and the first BAR2 access still
        aborted. So the aperture is opened and closed again before use. The
        edge is therefore repeated at the last instruction where it is still
        safe, with nothing between it and the copy."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = function_body(source, "AppleBcmWifiHwDownloadFirmware")

        reedge = download.index("AppleBcmWifiHwRearmSysMemDecoderForD0")
        refresh = download.index("AppleBcmWifiHwRefreshRamInfoAfterReset",
                                 reedge)
        flush = download.index("AppleBcmWifiHwPublishTelemetryAtSite", refresh)
        copy = download.index("TcmCopyIn(Context, hw->RamBase", flush)
        self.assertLess(reedge, refresh)
        self.assertLess(refresh, flush)
        self.assertLess(flush, copy)

        # Between the re-edge and the copy there must be no config-space or
        # PCIe2 register traffic at all -- that is what "zero gap" means.
        gap = download[refresh:copy]
        for banned in ("AppleBcmWifiConfigWrite32", "Pcie2Write32",
                       "AppleBcmWifiHwSizeNativeTcmAperture",
                       "AppleBcmWifiHwEnterDownloadState"):
            self.assertNotIn(banned, gap)

        # Both edges must survive in the record; the second must not
        # overwrite the first.
        self.assertIn("tcm_reedge_performed", download)
        self.assertIn("savedPerformed", download)

    def test_the_doorbell_is_sampled_either_side_and_records_what_it_wrote(self):
        """MEASURED 2026-08-06, 0.52 gen 69: the radio RUNS -- image verified
        in SRAM, signed_step 18, firmware_status 0, and the firmware published
        its own shared-info pointer (0xe9bf1640 -> 0x0043b800). The rings then
        built (ring_status 0), GET_VERSION went out, and nothing came back:
        stage 13 with 0xC00000B5 STATUS_IO_TIMEOUT.

        Not an interrupt-wait bug -- the bounded wait drains the rings itself
        every iteration, and no MSI has ever been delivered here. So the
        record must separate 'the firmware never saw the doorbell' from 'the
        completion landed and nobody read it', and that means sampling the
        ring indices either side of the doorbell write and recording the
        address and value actually written."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        submit = strip_c_comments(
            function_body(source, "AppleBcmWifiRingSubmitLocked"))

        before = submit.index("h2d_write_index_before")
        bell = submit.index("AppleBcmWifiRingDoorbell(Context)", before)
        after = submit.index("h2d_write_index_after", bell)
        self.assertLess(before, bell,
                        "the baseline must be sampled BEFORE the doorbell")
        self.assertLess(bell, after,
                        "the second sample must follow the doorbell write")

        # The baseline is latched once, so later submits cannot erase the
        # state at the layer's first device-visible action.
        self.assertIn("APPLE_BCM_WIFI_MSGBUF_BEFORE_LATCHED", submit)

        # Stamped AND FLUSHED before the first doorbell -- the first thing
        # this layer does that the device can see. Named, since 0.54, so the
        # record it writes cannot be mistaken for a terminal one.
        flush = submit.index("APPLE_BCM_WIFI_PUBLISH_SITE_PRE_FIRST_DOORBELL")
        self.assertLess(flush, bell,
                        "the record must be flushed before the first doorbell")

        # The doorbell records what it really wrote rather than leaving the
        # reader to re-derive it from Reg.H2DMailbox0.
        doorbell = strip_c_comments(
            function_body(source, "AppleBcmWifiRingDoorbell"))
        self.assertIn("doorbell_address", doorbell)
        self.assertIn("doorbell_value", doorbell)
        self.assertIn("APPLE_BCM_WIFI_MSGBUF_DOORBELL_ARMED", doorbell)
        self.assertIn("InterlockedIncrement(&hw->DoorbellWrites)", doorbell)

    def test_the_msgbuf_samples_read_back_from_device_storage_and_receipt_each_half(self):
        """Reporting Ring->State would prove only that this driver
        incremented one of its own variables -- the exact class of phantom
        that has cost this project seven rounds (a receipt declared and
        cleared but never set, a hardcoded 0xffffffff that survived 25
        versions, a read skipped by an over-broad gate, an initialiser
        mistaken for a verdict). The value must come back out of
        device-visible memory, and each half must carry its own receipt so a
        refused window move can never read as an index of zero."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        sampler = strip_c_comments(
            function_body(source, "AppleBcmWifiSampleRingIndices"))
        accessor = strip_c_comments(
            function_body(source, "AppleBcmWifiRingIndexRead16"))

        # Read back through the negotiated device-visible index storage, not
        # from cached host state. The accessor covers both firmware modes:
        # TCM slots and the host DMA index buffer.
        self.assertIn("AppleBcmWifiRingIndexRead16", sampler)
        self.assertIn("TcmRead16", accessor)
        self.assertIn("IndexBufferVirtual", accessor)
        self.assertNotIn("Ring->State.write_index", sampler)
        self.assertNotIn("Ring->State.read_index", sampler)

        # Both ends of the ring, and the right way round for each direction.
        self.assertIn("Ring->HostToDevice", sampler)
        self.assertIn("Ring->WriteIndexSlot", sampler)
        self.assertIn("Ring->ReadIndexSlot", sampler)

        # A receipt per half, set only when the read actually succeeded.
        self.assertIn(
            "if (AppleBcmWifiRingIndexRead16(Context, hostSlot, &hostIndex))",
            sampler)
        self.assertIn(
            "if (AppleBcmWifiRingIndexRead16(Context, deviceSlot, &deviceIndex))",
                      sampler)

        # A ring that is not live has no meaningful TCM addresses yet.
        self.assertIn("if (!Ring->Live)", sampler)

    def test_the_timeout_sample_is_the_one_that_spans_the_wait(self):
        """The samples taken either side of the doorbell are microseconds
        apart, so they can only ever say 'the doorbell went out'. A completion
        that arrives milliseconds later is invisible to them. The sample in
        the timeout branch is an INDEPENDENT read of the device's D2H write
        index -- independent of the ring maths the drain path relies on -- and
        it is what separates 'the firmware never answered' from 'it answered
        and the drain never saw it'."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        ioctl = strip_c_comments(
            function_body(source, "AppleBcmWifiHwIoctlHeld"))

        timeout = ioctl.index("APPLE_BCM_WIFI_MSGBUF_TIMEOUT_SAMPLED")
        sample = ioctl.index("h2d_write_index_at_timeout", timeout)
        dump = ioctl.index("AppleBcmWifiDumpFirmwareConsole", sample)
        self.assertLess(timeout, sample)
        self.assertLess(sample, dump,
                        "sample the indices before dumping the console, so a "
                        "console read that faults cannot cost the sample")

        # It must be reached only on the timeout path, after the full wait.
        wait = ioctl.index("APPLE_BCM_WIFI_IOCTL_TIMEOUT_MS")
        self.assertLess(wait, timeout)

    def test_service_rings_only_stamps_and_both_drainers_are_counted(self):
        """AppleBcmWifiHwServiceRings() is reachable at DISPATCH_LEVEL from
        the DPC, and AppleBcmWifiPublishTelemetry() does registry I/O -- a
        flush placed there is the bugcheck the publish gate exists to refuse.
        It may stamp; it may never publish.

        And it shares the single-drainer token with the poll timer, which is
        started BEFORE GET_VERSION is issued. So the poll path's messages must
        be counted too, or service_rings_messages == 0 cannot distinguish
        'nobody consumed the completion' from 'the other drainer did'."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        service = strip_c_comments(
            function_body(source, "AppleBcmWifiHwServiceRingsHeld"))

        # STAMP ONLY. No publish, no flush, at any depth of this function.
        self.assertNotIn("AppleBcmWifiHwPublishTelemetry", service)
        self.assertNotIn("AppleBcmWifiPublishTelemetry", service)

        # Entries are counted BEFORE the single-drainer gate and sweeps after
        # it, so a drain starved of the token is visible as starvation rather
        # than as an empty ring.
        entries = service.index("InterlockedIncrement(&hw->ServiceRingsPasses)")
        gate = service.index("InterlockedCompareExchange(&hw->DrainBusy",
                             entries)
        sweeps = service.index("InterlockedIncrement(&hw->ServiceRingsSweeps)",
                               gate)
        self.assertLess(entries, gate,
                        "the pass count must be taken before the gate")
        self.assertLess(gate, sweeps)

        # The per-ring return value must be accumulated, not discarded -- that
        # discard is why the record could not tell an unproduced completion
        # from an unseen one.
        self.assertIn("processed += AppleBcmWifiDrainRing", service)
        self.assertIn("InterlockedExchangeAdd(&hw->ServiceRingsMessages",
                      service)

        # The other drainer counts its own messages the same way.
        poll = strip_c_comments(
            function_body(source, "AppleBcmWifiHwPollServiceHeld"))
        self.assertIn("InterlockedIncrement(&hw->PollServicePasses)", poll)
        self.assertIn("InterlockedExchangeAdd(&hw->PollServiceMessages", poll)

    def test_every_msgbuf_counter_has_a_real_setter(self):
        """Four rounds were lost to values that read as measurements while
        being unmeasured. A counter that is declared, copied into the record
        and never incremented is exactly that failure. Every msgbuf counter
        must be written by an Interlocked increment somewhere in the driver,
        and read into the record only at publish time -- because publish is
        the one place guaranteed to be at PASSIVE_LEVEL."""
        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        wifi = (ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.c").read_text()
        publish = strip_c_comments(
            function_body(wifi, "AppleBcmWifiPublishTelemetry"))

        counters = {
            "doorbell_writes": "DoorbellWrites",
            "service_rings_passes": "ServiceRingsPasses",
            "service_rings_messages": "ServiceRingsMessages",
            "service_rings_sweeps": "ServiceRingsSweeps",
            "poll_service_passes": "PollServicePasses",
            "poll_service_messages": "PollServiceMessages",
            "drain_collisions": "DrainCollisions",
        }
        for field, member in counters.items():
            self.assertIn(field, publish,
                          f"{field} must be copied into the record")
            self.assertRegex(
                strip_c_comments(hardware),
                r"Interlocked(Increment|ExchangeAdd)\(&hw->" + member,
                f"{member} must have a real Interlocked setter, not just a "
                f"declaration and a copy")

        # The copy happens at publish, which enforces PASSIVE_LEVEL itself.
        self.assertIn("publish_irql_refusals", publish)

    def test_every_published_record_names_the_site_that_wrote_it(self):
        """MEASURED 2026-08-06, 0.53 gen 93: FIRST_DOORBELL_FLUSHED set,
        DOORBELL_ARMED clear -- and it was read as the doorbell having failed.
        It had not. The flush that wrote that record runs BEFORE the doorbell,
        so DOORBELL_ARMED is guaranteed absent from it whatever happens next.
        That is the same trap download_step was added for, rebuilt one layer
        up by the version meant to end it -- the eighth such phantom.

        The fix has to be general, because no amount of care at one call site
        stops the next one: the record names WHICH publish wrote it, so the
        boundary between measured and unmeasured is read off rather than
        inferred."""
        wifi = (ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.c").read_text()
        publish = strip_c_comments(
            function_body(wifi, "AppleBcmWifiPublishTelemetry"))

        # The site is stamped INSIDE the publish, immediately before the bytes
        # go out -- not at the call site, where a refusal would leave the
        # previous site's value behind.
        stamp = publish.index("publish_last_site = Site")
        write = publish.index("WdfRegistryAssignValue", stamp)
        self.assertLess(stamp, write,
                        "the site must be stamped before the record is written")

        # Counted on every attempt, including the ones the IRQL gate refuses.
        count = publish.index("publish_count++")
        gate = publish.index("KeGetCurrentIrql() > PASSIVE_LEVEL", count)
        self.assertLess(count, gate,
                        "a refused publish is still an attempt and must count")

        # No publish may go out unnamed.
        self.assertNotIn("AppleBcmWifiPublishTelemetry(Context, FALSE);", wifi)
        self.assertNotIn("AppleBcmWifiPublishTelemetry(context, TRUE);", wifi)

    def test_host_ready_is_receipted_not_inferred_from_a_step(self):
        """PHANTOM #11. datapath_step HOST_READY_DONE and hw->HostReady both
        sat OUTSIDE the if/else that writes H2DMailbox1, so the step proved
        only that the branch was reached -- while being named for the
        doorbell. MEASURED 2026-08-06, 0.58 gen 109: datapath_step 7 COMPLETE
        was read as proof host-ready had been signalled, against a firmware
        that consumed nothing across 266 doorbells to the correct register.

        A receipt placed where control flow always reaches it, describing
        something that only sometimes happens, is the same defect as the ten
        before it."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        datapath = strip_c_comments(
            function_body(source, "AppleBcmWifiHwStartDatapath"))

        # The shared flags that DECIDE the write must be in the record, or the
        # next reader has to be told what they were.
        self.assertIn("firmware_shared_flags", datapath)

        # Reached is stamped before the decision; written only inside it.
        reached = datapath.index("APPLE_BCM_WIFI_HOST_READY_REACHED")
        advertised = datapath.index("APPLE_BCM_WIFI_HOST_READY_ADVERTISED",
                                    reached)
        written = datapath.index("APPLE_BCM_WIFI_HOST_READY_WRITTEN", reached)
        store = datapath.index("Pcie2Write32(Context, hw->Reg.H2DMailbox1",
                               written)
        returned = datapath.index("APPLE_BCM_WIFI_HOST_READY_RETURNED", store)
        self.assertLess(reached, advertised)
        self.assertLess(written, store,
                        "WRITTEN is stamped before the store, so a store that "
                        "never returns still leaves evidence it was tried")
        self.assertLess(store, returned,
                        "RETURNED is stamped after the store")

        # The skipped path must say so rather than falling through silently.
        self.assertIn("APPLE_BCM_WIFI_HOST_READY_SKIPPED", datapath)

        # A forced doorbell must never be confusable with an advertised one.
        forced = datapath.index("APPLE_BCM_WIFI_HOST_READY_FORCED")
        self.assertIn("APPLE_BCM_WIFI_REG_HOST_READY_FORCE", datapath)
        self.assertGreater(forced, 0)

        # The knob defaults OFF: measurement before behaviour change, which is
        # the rule every wasted boot in this project was spent learning.
        knob = datapath.index("APPLE_BCM_WIFI_REG_HOST_READY_FORCE")
        self.assertIn("0u", datapath[knob:knob + 120],
                      "HostReadyForce must default to 0")

    def test_the_catch_all_publish_site_is_not_load_bearing(self):
        """MEASURED 2026-08-06, 0.55 gen 97: the history read

            3  6 6 6 6 6 6 6  1  4  10 10 10 10 10 10

        -- a complete narrative of a start in sixteen bytes, and the first
        record in this driver to show sequence rather than one terminal state.
        But the seven entries carrying all the information were HARDWARE_PROBE,
        a catch-all then shared by thirteen call sites across four unrelated
        subsystems. A trace whose most interesting run is a catch-all still
        needs a second question asked.

        Site 6 survives as a genuine catch-all for anything not yet named,
        which is the honest thing for it to be -- but no named subsystem may
        publish through it."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        stripped = strip_c_comments(source)

        # Every publish in the hardware layer names its subsystem.
        self.assertNotIn("AppleBcmWifiHwPublishTelemetryNow(", stripped,
                         "the hardware layer must publish through the "
                         "site-naming entry point, not the catch-all")

        for function, site in (
            ("AppleBcmWifiHwMarkDownloadStep",
             "APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_STEP"),
            ("AppleBcmWifiHwSamplePostRelease",
             "APPLE_BCM_WIFI_PUBLISH_SITE_POST_RELEASE_SAMPLE"),
            ("AppleBcmWifiHwProbeTcmRamBase",
             "APPLE_BCM_WIFI_PUBLISH_SITE_TCM_RAMBASE_PROBE"),
            ("AppleBcmWifiHwDownloadFirmware",
             "APPLE_BCM_WIFI_PUBLISH_SITE_DOWNLOAD_ENTRY"),
        ):
            body = strip_c_comments(function_body(source, function))
            self.assertIn(site, body,
                          f"{function} must publish under its own site")

    def test_a_retry_cannot_erase_the_start_that_told_us_something(self):
        """MEASURED 2026-08-06: generation 93 is the only start that has ever
        reached the msgbuf layer. It never returned, PnP retried, and 94, 95
        and 96 each overwrote the single registry value in turn -- so by the
        time it could be read again it was gone.

        That is the shape of the problem, not bad luck: on a device PnP
        retries after every failure the informative run is always the first,
        and the first is always the one destroyed. The mirror must therefore
        run on EVERY publish, not only terminal ones -- generation 93 never
        reached a terminal publish at all."""
        wifi = (ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.c").read_text()
        publish = strip_c_comments(
            function_body(wifi, "AppleBcmWifiPublishTelemetry"))

        # Keyed by generation, so consecutive starts cannot collide.
        self.assertIn("start_generation %", publish)
        self.assertIn("APPLE_BCM_WIFI_TELEMETRY_SLOT_COUNT", publish)

        # Written under the SAME already-open key: one extra value assignment,
        # no extra open/close/flush. 0.53 added a thousand config-space window
        # moves to the path it measured; that does not happen twice.
        main_write = publish.index("WdfRegistryAssignValue(key, &valueName")
        mirror = publish.index("WdfRegistryAssignValue(key, &slotName",
                               main_write)
        close = publish.index("WdfRegistryClose", mirror)
        self.assertLess(main_write, mirror,
                        "the live record is written before the mirror")
        self.assertLess(mirror, close,
                        "the mirror must reuse the open key, not open its own")
        self.assertEqual(publish.count("WdfDeviceOpenRegistryKey"), 1,
                         "exactly one key open per publish")

        # Unconditional -- not gated on failure, not gated on a terminal site.
        gate = publish[main_write:mirror]
        for banned in ("if (!NT_SUCCESS(status)) {\n        return",
                       "Site =="):
            self.assertNotIn(banned, gate,
                             "the mirror must not be conditional on the "
                             "outcome or on which site is publishing")

        # Best-effort: a slot that cannot be written must never fail a start.
        tail = publish[mirror:]
        self.assertIn("slotStatus", tail)
        self.assertNotIn("return slotStatus", tail)

    def test_every_download_ladder_rung_is_actually_stamped(self):
        """PHANTOM #9. APPLE_BCM_WIFI_DOWNLOAD_STEP_SHARED_WORD_ZEROED had
        existed since 0.49 as step 3 of an ORDERED ladder whose contract is
        "each is stamped once its step has COMPLETED, so the record names the
        last thing that finished". Nothing ever stamped it. download_step
        jumped 2 -> 4, so a download that died anywhere between the read-back
        and the trailer reported 2 -- which a reader places at the shared-word
        zeroing, when it could be anywhere in a span that also holds the NVRAM
        strip, the placement and the random seed.

        A missing rung is worse than a missing field: a field's absence is
        visible, a rung's absence silently relabels every failure below it.

        MEASURED, and this is what caught it: 0.56 gen 98's history read
        16 11 11 11 12 11 11 -- five download-step publishes for a six-rung
        ladder, matching the five call sites exactly. The trace counted the
        rungs and found one missing."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        stripped = strip_c_comments(source)

        rungs = (
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_IMAGE_COPIED",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_READBACK_VERIFIED",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_SHARED_WORD_ZEROED",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_TRAILER_BUILT",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_CA7_RELEASE_ISSUED",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_WAIT_ENTERED",
        )
        for rung in rungs:
            self.assertIn(rung, stripped,
                          f"{rung} is declared but never stamped -- it is a "
                          "rung that cannot be reached, and it relabels every "
                          "failure below it")

        # The shared-word rung must be stamped where the word is actually
        # zeroed, not somewhere convenient.
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        zeroed = download.index("TcmWrite32(Context, sharedAddressWordOffset, 0)")
        stamp = download.index(
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_SHARED_WORD_ZEROED", zeroed)
        trailer = download.index(
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_TRAILER_BUILT", stamp)
        self.assertLess(zeroed, stamp,
                        "the rung is stamped after the write it names")
        self.assertLess(stamp, trailer,
                        "and before the rung that follows it")

    def test_the_publish_history_is_a_shift_register_newest_last(self):
        """publish_count = 25 (gen 96) is a number with no shape -- normal for
        a start that stamps eight stages, seven download steps and six
        teardown stages, and indistinguishable from a loop. The order is what
        tells them apart."""
        wifi = (ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.c").read_text()
        publish = strip_c_comments(
            function_body(wifi, "AppleBcmWifiPublishTelemetry"))

        # The carry must be read out of the second half BEFORE either half is
        # shifted, or the entry crossing the boundary is lost.
        carry = publish.index("carry = tail[0]")
        shift = publish.index("RtlMoveMemory", carry)
        newest = publish.index(
            "tail[APPLE_BCM_WIFI_PUBLISH_HISTORY_SPLIT - 1u] =", shift)
        write = publish.index("WdfRegistryAssignValue(key, &valueName", newest)
        self.assertLess(carry, shift,
                        "the boundary entry is saved before the shift")
        self.assertLess(shift, newest,
                        "shift first, then place the newest site")
        self.assertLess(newest, write,
                        "the history must be current in the record it names")

        # Each half is shifted within its own declared array. Indexing off the
        # end of the first one is undefined behaviour that happens to work,
        # which is not something this driver relies on.
        self.assertNotIn("publish_site_history[APPLE_BCM_WIFI_PUBLISH_"
                         "HISTORY_DEPTH", publish)

    def test_the_first_doorbell_is_bracketed_by_two_named_publishes(self):
        """A single flush before the doorbell makes the doorbell's own
        receipts unreachable in the only record that survives. Two publishes,
        named differently, turn the same evidence into an answer:
        PRE_FIRST_DOORBELL means execution stopped at or before the write,
        POST_FIRST_DOORBELL means it completed and the fault is later."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        submit = strip_c_comments(
            function_body(source, "AppleBcmWifiRingSubmitLocked"))

        pre = submit.index("APPLE_BCM_WIFI_PUBLISH_SITE_PRE_FIRST_DOORBELL")
        bell = submit.index("AppleBcmWifiRingDoorbell(Context)", pre)
        post = submit.index("APPLE_BCM_WIFI_PUBLISH_SITE_POST_FIRST_DOORBELL",
                            bell)
        self.assertLess(pre, bell)
        self.assertLess(bell, post,
                        "the second publish must follow the doorbell write")

        # The flush-returned receipt is set AFTER the pre-doorbell publish, so
        # it can only ever surface in a later record -- which is what makes it
        # able to exonerate or implicate the flush itself.
        flush = submit.index("APPLE_BCM_WIFI_PUBLISH_SITE_PRE_FIRST_DOORBELL")
        returned = submit.index("APPLE_BCM_WIFI_MSGBUF_FIRST_FLUSH_RETURNED",
                                flush)
        self.assertLess(flush, returned)

    def test_the_doorbell_write_is_straddled_not_merely_announced(self):
        """DOORBELL_ARMED alone cannot distinguish "the MMIO write faulted"
        from "execution never got there" -- gen 93 needed exactly that
        distinction and no single bit can carry it. The counters straddle the
        write, and the address and value are stamped BEFORE it so they survive
        a write that never returns."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        doorbell = strip_c_comments(
            function_body(source, "AppleBcmWifiRingDoorbell"))

        stamp = doorbell.index("doorbell_address")
        attempt = doorbell.index("InterlockedIncrement(&hw->DoorbellAttempts)",
                                 stamp)
        write = doorbell.index("Pcie2Write32(Context, doorbellAddress",
                               attempt)
        done = doorbell.index("InterlockedIncrement(&hw->DoorbellCompletions)",
                              write)
        returned = doorbell.index("APPLE_BCM_WIFI_MSGBUF_DOORBELL_RETURNED",
                                  write)
        self.assertLess(stamp, attempt,
                        "the address must be recorded before the write")
        self.assertLess(attempt, write)
        self.assertLess(write, done)
        self.assertLess(write, returned)

    def test_the_instrumentation_does_not_change_the_cost_of_the_rx_path(self):
        """0.53 sampled four TCM indices on EVERY doorbell. Every RX-buffer
        post rings the same doorbell and there are up to 256 of them, so that
        added roughly a thousand config-space window moves to StartDatapath --
        inside the exact region gen 93 stopped in, and absent from 0.52, which
        got further. Instrumentation that changes the cost of the path it
        measures is not instrumentation.

        Every index this block discriminates lives on the control ring, so the
        skip costs nothing; it is receipted so it can never look like a sample
        that returned zeros."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        submit = strip_c_comments(
            function_body(source, "AppleBcmWifiRingSubmitLocked"))

        guard = submit.index(
            "Ring->Id != (uint16_t)APPLE_BCM_WIFI_RING_H2D_CONTROL_SUBMIT")
        sample = submit.index("AppleBcmWifiSampleControlRings", guard)
        self.assertLess(guard, sample,
                        "the non-control skip must precede any sampling")
        self.assertIn("APPLE_BCM_WIFI_MSGBUF_SAMPLE_SKIPPED_NON_CONTROL",
                      submit)

        # The skipped path must still ring the doorbell -- the guard is about
        # sampling cost, never about whether the submit completes.
        skipped = submit[guard:sample]
        self.assertIn("AppleBcmWifiRingDoorbell(Context)", skipped)

    def test_the_datapath_marker_covers_where_gen_93_stopped(self):
        """gen 93 stopped inside AppleBcmWifiHwStartDatapath(), after the
        first doorbell and before anything published again -- a region running
        up to 265 submits, an unmask and the host-ready doorbell, none of
        which the record could name.

        The steps are published WITHOUT ZwFlushKey on purpose: six synchronous
        hive flushes inside a PnP start callback would be a new hazard, and
        the two flushes bracketing the first doorbell already cover the case
        where the machine does not survive."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        setter = strip_c_comments(
            function_body(source, "AppleBcmWifiHwSetDatapathStep"))
        self.assertIn("APPLE_BCM_WIFI_PUBLISH_SITE_DATAPATH_STEP", setter)
        self.assertIn("FALSE", setter,
                      "the datapath markers must not force a hive flush")

        datapath = strip_c_comments(
            function_body(source, "AppleBcmWifiHwStartDatapath"))
        order = [
            "APPLE_BCM_WIFI_DATAPATH_STEP_ENTERED",
            "APPLE_BCM_WIFI_DATAPATH_STEP_IOCTLRESP_POSTED",
            "APPLE_BCM_WIFI_DATAPATH_STEP_EVENT_BUFFERS_POSTED",
            "APPLE_BCM_WIFI_DATAPATH_STEP_RX_BUFFERS_POSTED",
            "APPLE_BCM_WIFI_DATAPATH_STEP_MAILBOX_UNMASKED",
            "APPLE_BCM_WIFI_DATAPATH_STEP_HOST_READY_DONE",
            "APPLE_BCM_WIFI_DATAPATH_STEP_COMPLETE",
        ]
        positions = [datapath.index(name) for name in order]
        self.assertEqual(positions, sorted(positions),
                         "the datapath markers must appear in step order")


class BluetoothPhaseSplitTests(unittest.TestCase):
    def setUp(self):
        source = BT_C.read_text()
        self.prepare = function_body(source, "AppleBcmBtPrepareHardwarePhysical")
        self.phase2 = function_body(source, "AppleBcmBtStartInterruptDependentPhase")

    def test_prepare_hardware_never_boots_the_controller(self):
        for call in (
            "AppleBcmBtBootFirmware",
            "AppleBcmBtSetupRti",
            "AppleBcmBtSetupHciRings",
            "AppleBcmBtRunHciInit",
        ):
            self.assertNotIn(
                call,
                self.prepare,
                f"{call} waits on the controller and must run with the "
                "interrupt connected",
            )
            self.assertIn(call, self.phase2)

    def test_dart_client_is_acquired_before_the_split(self):
        """Acquiring the DART client waits on a sibling driver, not on the
        controller, so it belongs in PrepareHardware where its failure is
        attributable to the provider rather than to the radio."""
        self.assertIn("AppleBcmDartClientAcquire", self.prepare)
        self.assertNotIn("AppleBcmDartClientAcquire", self.phase2)

    def test_prepare_hardware_does_not_claim_a_connected_message(self):
        self.assertNotIn(
            "one MSI message connected",
            BT_C.read_text(),
            "PrepareHardware cannot know that a message interrupt was "
            "connected: the framework has not connected anything yet, and "
            "IoConnectInterruptEx may still fall back to a line interrupt "
            "behind KMDF's FallBackServiceRoutine",
        )

    def test_the_physical_path_publishes_its_hci_child(self):
        """A healthy transport with no child PDO is indistinguishable from a
        missing radio: nothing binds MS_BTHX_BTHMINI and bthport never sees a
        controller. The synthetic path always published one; the physical path
        did not, so a fully working controller would still have looked like
        'Windows has no Bluetooth'."""
        self.assertIn("AppleBcmBtCreateChild", self.phase2)

    def test_line_based_connect_is_refused_a_second_time(self):
        self.assertIn(
            "ConnectedMessageSignaled",
            self.phase2,
            "a resource-level check cannot catch a silent IoConnectInterruptEx "
            "fallback; the connected state must be checked independently",
        )


class GateInstrumentationTests(unittest.TestCase):
    def test_gates_one_and_two_run_in_prepare_hardware(self):
        for path, name in (
            (WIFI_C, "AppleBcmWifiEvtPrepareHardwarePhysical"),
            (BT_C, "AppleBcmBtPrepareHardwarePhysical"),
        ):
            body = function_body(path.read_text(), name)
            self.assertIn("AppleBcmInterruptDiagReadPolicy", body)
            self.assertIn("AppleBcmInterruptDiagDescribeResources", body)

    def test_gates_three_and_four_run_after_the_connect(self):
        for path, name in (
            (WIFI_C, "AppleBcmWifiStartInterruptDependentPhase"),
            (BT_C, "AppleBcmBtStartInterruptDependentPhase"),
        ):
            body = function_body(path.read_text(), name)
            self.assertIn("AppleBcmInterruptDiagDescribeConnected", body)
            self.assertIn("AppleBcmInterruptDiagReportMsi", body)

    def test_the_msi_address_expectation_is_live_not_compiled_in(self):
        """The address pci.sys programmed is compared against the doorbell IOVA
        the DART provider reported for THIS boot. Comparing against a constant
        would pass even if the provider and the HAL disagreed, which is the
        exact drift that makes every message fault in the DART."""
        for path, name in (
            (WIFI_C, "AppleBcmWifiStartInterruptDependentPhase"),
            (BT_C, "AppleBcmBtStartInterruptDependentPhase"),
        ):
            body = function_body(path.read_text(), name)
            self.assertIn("MsiDoorbellIova", body)

    def test_each_driver_summarizes_the_gate_ladder_once(self):
        for path in (WIFI_C, BT_C):
            source = path.read_text()
            self.assertEqual(
                source.count("AppleBcmInterruptDiagSummarize"),
                1,
                f"{path.name} must emit exactly one MSI-GATES verdict per start",
            )


class SharedSourceTests(unittest.TestCase):
    def test_the_diagnostics_core_is_portable(self):
        """AppleBcmMsiDiag.c must stay host-testable: no kernel headers."""
        source = (COMMON / "AppleBcmMsiDiag.c").read_text()
        for forbidden in ("<ntddk.h>", "<wdf.h>", "<wdm.h>"):
            self.assertNotIn(forbidden, source)

    def test_both_builds_compile_the_shared_diagnostics(self):
        for path in (WIFI_BUILD, BT_BUILD):
            script = path.read_text()
            for source in ("AppleBcmMsiDiag.c", "AppleBcmInterruptDiag.c"):
                self.assertIn(
                    source,
                    script,
                    f"{path.name} must compile {source} or the driver will not "
                    "link",
                )

    def test_the_mirrored_line_base_is_guarded_by_a_static_assert(self):
        test_source = (COMMON / "tests" / "AppleBcmMsiDiagTests.c").read_text()
        self.assertIn("NTASI_AIC2_T6020_MSI_ADDRESS == NTASI_DART_MSI_DOORBELL_IOVA",
                      test_source)
        self.assertIn(
            "NTASI_APPLE_BCM_MSI_AIC_LINE_BASE == NTASI_AIC2_T6020_MSI_FIRST",
            test_source,
        )


class VersionTests(unittest.TestCase):
    def test_both_radios_moved_off_the_version_that_never_ran(self):
        """0.4.0.0 is the signed build whose bring-up ran entirely before the
        interrupt was connected. The behaviour change is large enough that the
        two must be distinguishable in a deploy log.

        Asserts "strictly newer than 0.4.0.0", NOT a literal version.

        This used to pin the string "0.5.0.0". That fought the one thing this
        INF value exists to do: `dism /Add-Driver` will NOT replace a package
        in the driver store whose DriverVer is unchanged, so a bump is
        MANDATORY whenever the INF's content changes. MEASURED 2026-07-31:
        AppleBcmWifi's INF gained a ManifestPath AddReg, was deployed twice
        with DriverVer still 07/30/2026,0.5.0.0, and Windows kept serving the
        OLD package -- the devnode never got ManifestPath and stayed at
        0xC0000182 through an uninstall + rescan. A literal pin here would
        have made the necessary fix look like a test regression.
        """
        floor = (0, 4, 0, 0)
        for path in (
            ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.inx",
            ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.inx",
        ):
            line = next(
                text for text in path.read_text().splitlines()
                if text.startswith("DriverVer")
            )
            version = tuple(int(part) for part in line.split(",")[1].split("."))
            self.assertGreater(
                version, floor, f"{path.name}: {line} is not newer than 0.4.0.0"
            )


if __name__ == "__main__":
    unittest.main()
