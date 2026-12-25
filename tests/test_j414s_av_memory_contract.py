#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Memory-map contracts for the J414s audio/video bring-up.

The load-bearing question this file answers is the cheapest high-value check in
the whole camera effort, and it needs no hardware:

    Does Mu hand Windows any part of the ISP firmware carveout?

The ISP firmware is placed in DRAM by iBoot, before Windows exists.  If any of
that range ends up inside the memory Windows is told it owns, Windows will
allocate over it and the camera is dead before the driver loads -- there is no
way to recover a firmware image the OS has already scribbled on.

The answer, from first-hand evidence, is NO: the carveout ends 1.75 MiB below
`boot_args.phys_base`.  This file pins that so a future m1n1/Mu change that
moved the guest base downward would be caught here rather than on hardware.

Nothing here touches hardware.  It reads a captured ADT and captured boot_args
text, both already on disk, and skips (loudly) when they are absent.
"""

from __future__ import annotations

import os
import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]

_evidence_root = os.environ.get("AURORA_EVIDENCE_ROOT")
EVIDENCE_ROOT = Path(_evidence_root).expanduser() if _evidence_root else None

# ---------------------------------------------------------------------------
# The ISP firmware carveout, from the live ADT's isp0 `segment-ranges`.
#
# These are duplicated from drivers/AppleIsp/AppleIspCore.h deliberately: this
# test is the independent side of the cross-check, so it must not import the
# numbers it is checking.  test_driver_header_agrees() closes the loop.
# ---------------------------------------------------------------------------
ISP_FW_CARVEOUT_PHYS = 0x100009FC000
ISP_FW_CARVEOUT_END = 0x10001C80000

# ---------------------------------------------------------------------------
# The guest memory window.  boot_args revision 2 as printed by m1n1 on this
# machine; identical in every capture taken so far, across several different
# m1n1 builds and chainload paths.
# ---------------------------------------------------------------------------
EXPECTED_PHYS_BASE = 0x10001E40000
EXPECTED_MEM_SIZE = 0x3D945C000


def _captured_boot_args() -> list[tuple[int, int]]:
    """Every (phys_base, mem_size) pair m1n1 printed in the captured logs."""
    if EVIDENCE_ROOT is None or not EVIDENCE_ROOT.is_dir():
        return []
    found: list[tuple[int, int]] = []
    for path in EVIDENCE_ROOT.rglob("*.log"):
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        if "phys_base" not in text:
            continue
        # m1n1 prints the fields in a fixed order inside one boot_args dump.
        for match in re.finditer(
            r"phys_base:\s*(0x[0-9a-fA-F]+).*?mem_size:\s*(0x[0-9a-fA-F]+)",
            text,
            re.DOTALL,
        ):
            found.append((int(match.group(1), 16), int(match.group(2), 16)))
    return found


class IspCarveoutVsGuestMemoryTests(unittest.TestCase):
    def test_carveout_geometry(self) -> None:
        self.assertLess(ISP_FW_CARVEOUT_PHYS, ISP_FW_CARVEOUT_END)
        size = ISP_FW_CARVEOUT_END - ISP_FW_CARVEOUT_PHYS
        self.assertEqual(size, 0x1284000)
        # ~18.5 MiB, and 16 KiB-aligned at both ends (DART page size).
        self.assertEqual(ISP_FW_CARVEOUT_PHYS % 0x4000, 0)
        self.assertEqual(ISP_FW_CARVEOUT_END % 0x4000, 0)

    def test_carveout_is_below_the_guest_window(self) -> None:
        """THE check.  Windows must never be handed the ISP firmware."""
        guest_lo = EXPECTED_PHYS_BASE
        guest_hi = EXPECTED_PHYS_BASE + EXPECTED_MEM_SIZE

        overlaps = not (ISP_FW_CARVEOUT_END <= guest_lo
                        or ISP_FW_CARVEOUT_PHYS >= guest_hi)
        self.assertFalse(
            overlaps,
            "ISP firmware carveout 0x%x..0x%x overlaps the guest memory window "
            "0x%x..0x%x -- the camera cannot work until this is fixed"
            % (ISP_FW_CARVEOUT_PHYS, ISP_FW_CARVEOUT_END, guest_lo, guest_hi),
        )
        # Record the margin.  It is small (1.75 MiB), which is exactly why this
        # is a test and not a comment: iBoot packs its carveouts against the
        # guest base, so a change on either side could close the gap.
        self.assertEqual(guest_lo - ISP_FW_CARVEOUT_END, 0x1C0000)

    def test_captured_boot_args_match_the_pinned_window(self) -> None:
        captured = _captured_boot_args()
        if not captured:
            self.skipTest(
                "no captured boot_args under %s; the pinned window cannot be "
                "re-derived; set AURORA_EVIDENCE_ROOT to captured evidence"
            )
        # Every capture must agree, and must agree with the pinned constants.
        for phys_base, mem_size in captured:
            self.assertEqual(phys_base, EXPECTED_PHYS_BASE)
            self.assertEqual(mem_size, EXPECTED_MEM_SIZE)
            self.assertLessEqual(
                ISP_FW_CARVEOUT_END,
                phys_base,
                "a captured boot_args puts the guest base at 0x%x, inside or "
                "below the ISP firmware carveout" % phys_base,
            )

    def test_driver_header_agrees(self) -> None:
        """Cross-check: the driver's own constants must match this file's."""
        header = REPO / "drivers/AppleIsp/AppleIspCore.h"
        if not header.is_file():
            self.skipTest("drivers/AppleIsp/AppleIspCore.h is not present")
        text = header.read_text(encoding="utf-8")

        def macro(name: str) -> int | None:
            m = re.search(r"#define\s+%s\s+(0x[0-9a-fA-F]+)" % name, text)
            return int(m.group(1), 16) if m else None

        phys = macro("NTASI_ISP_FW_CARVEOUT_PHYS")
        end = macro("NTASI_ISP_FW_CARVEOUT_END")
        self.assertIsNotNone(
            phys, "NTASI_ISP_FW_CARVEOUT_PHYS missing from AppleIspCore.h"
        )
        self.assertIsNotNone(
            end, "NTASI_ISP_FW_CARVEOUT_END missing from AppleIspCore.h"
        )
        self.assertEqual(phys, ISP_FW_CARVEOUT_PHYS)
        self.assertEqual(end, ISP_FW_CARVEOUT_END)


class SpeakerSafetyContractTests(unittest.TestCase):
    """Static fail-closed checks on the speaker-safety code.

    These are the checks that a code review would otherwise have to make by
    eye every time somebody edits the audio driver.  They are deliberately
    crude string checks: their job is to notice a dangerous edit, not to prove
    the model correct (AppleSpeakerSafetyCoreTests.c does that).
    """

    MCA = REPO / "drivers/AppleMcaAudio"

    def test_core_is_present_and_pins_the_j314_constants(self) -> None:
        core = (self.MCA / "AppleSpeakerSafetyCore.c").read_text(encoding="utf-8")
        # conf/apple/j314.conf, which conf/apple/j414.conf is a symlink to.
        for constant in (
            ".t_ambient_mdeg = 50000",
            ".t_hysteresis_mdeg = 5000",
            ".t_window_mdeg = 20000",
            ".channels = 12u",
            ".period = 4096u",
        ):
            self.assertIn(constant, core, f"missing globals constant: {constant}")
        self.assertIn(".tau_coil_ms = 3050", core)      # woofer
        self.assertIn(".tau_magnet_ms = 192450", core)
        self.assertIn(".tau_coil_ms = 2310", core)      # tweeter
        self.assertIn(".tau_magnet_ms = 61400", core)

    def test_model_uses_no_floating_point(self) -> None:
        """The model runs at DISPATCH_LEVEL; float/double are not available."""
        for name in ("AppleSpeakerSafetyCore.c", "AppleSpeakerSafetyCore.h",
                     "AppleMcaSpeakerSafety.c", "AppleMcaSpeakerSafety.h"):
            text = (self.MCA / name).read_text(encoding="utf-8")
            for line in text.splitlines():
                stripped = line.strip()
                if stripped.startswith("*") or stripped.startswith("/*") \
                        or stripped.startswith("//"):
                    continue
                self.assertNotRegex(
                    line,
                    r"\b(float|double)\b",
                    f"{name} uses floating point outside a comment: {line!r}",
                )

    def test_supervisor_starts_closed(self) -> None:
        core = (self.MCA / "AppleSpeakerSafetyCore.c").read_text(encoding="utf-8")
        self.assertIn("sup->armed = false;", core)
        self.assertIn("sup->tripped = false;", core)
        # The only way out of MUTED requires armed && !tripped && a fresh block.
        self.assertIn(
            "if (sup == NULL || sup->tripped || !sup->armed) {", core
        )

    def test_audible_output_is_not_authorised(self) -> None:
        """The single switch that would permit an audible level. Must be 0.

        While this is 0 the supervisor forces the resting attenuation to the
        locked value regardless of what any caller asks for, so no ACPI
        property, registry value or IOCTL can produce sound.  Flipping it is a
        decision for a human who has read drivers/AppleMcaAudio/SPEAKER_SAFETY.md section
        7 -- not something that lands as part of a driver change.
        """
        header = (self.MCA / "AppleSpeakerSafetyCore.h").read_text(encoding="utf-8")
        self.assertRegex(
            header,
            r"#define\s+NTASI_SPKSAFE_OUTPUT_AUTHORISED\s+0\b",
            "NTASI_SPKSAFE_OUTPUT_AUTHORISED must default to 0",
        )
        # ...and nothing in the build may define it to anything else.
        for name in ("build-macos.sh", "AppleMcaAudio.inx", "AppleMcaSpeakerSafety.c",
                     "AppleMcaAudio.c", "AppleMcaAudio.h"):
            path = self.MCA / name
            if not path.is_file():
                continue
            text = path.read_text(encoding="utf-8")
            self.assertNotIn(
                "NTASI_SPKSAFE_OUTPUT_AUTHORISED=1", text,
                f"{name} authorises audible output",
            )
            self.assertNotIn(
                "DNTASI_SPKSAFE_OUTPUT_AUTHORISED", text,
                f"{name} overrides the authorisation gate",
            )

    def test_render_gate_is_still_three_independent_gates(self) -> None:
        glue = (self.MCA / "AppleMcaSpeakerSafety.c").read_text(encoding="utf-8")
        self.assertIn("Adapter->RenderPermitted && Adapter->HardwareReady &&", glue)
        self.assertIn("ntasi_spksafe_render_permitted(&Adapter->Safety,", glue)

    def test_inf_does_not_enable_render(self) -> None:
        inf = (self.MCA / "AppleMcaAudio.inx").read_text(encoding="utf-8")
        self.assertIn("AllowSpeakerRender, %REG_DWORD%, 0", inf)
        self.assertNotIn("AllowSpeakerRender, %REG_DWORD%, 1", inf)

    def test_atsp_provision_checks_stereo_and_blocks_live_replacement(self) -> None:
        text = (self.MCA / "AppleMcaAudio.c").read_text(encoding="utf-8")
        provision = text.split("case IOCTL_NTASI_MCA_SGV2_PROVISION_ATSP:", 1)[1]
        provision = provision.split("case IOCTL_NTASI_MCA_SGV2_SET_CROSSOVER:", 1)[0]
        replace = provision.index("adapter->Atsp = nextAtsp;")
        for guard in (
            "prov->Channels != NTASI_MCA_RENDER_ENDPOINT_CHANNELS",
            "WdfSpinLockAcquire(adapter->CaptureLock);",
            "WdfSpinLockAcquire(adapter->HwLock);",
            "adapter->Sgv2.lease_active",
            "adapter->Telemetry.RenderPortConnected",
            "adapter->Telemetry.AmpsOutputActive",
            "status = STATUS_SHARING_VIOLATION;",
        ):
            self.assertLess(provision.index(guard), replace, guard)

    def test_orderly_stop_revokes_grant_without_latching_fault(self) -> None:
        text = (self.MCA / "AppleMcaSpeakerSafety.c").read_text(encoding="utf-8")
        stop = text.split("VOID AppleMcaSafetyStop(", 1)[1]
        stop = stop.split("VOID AppleMcaSafetySubmitSenseBlock(", 1)[0]
        self.assertIn("ntasi_sgv2_on_resume(&Adapter->Sgv2);", stop)
        self.assertIn("AppleMcaDmaDisconnectRenderPortT8103(Adapter);", stop)
        self.assertIn("AppleMcaSafetyApplyLocked(Adapter);", stop)
        self.assertNotIn("AppleMcaSafetyPanic(", stop)
        self.assertNotIn("ntasi_sgv2_on_hard_fault(", stop)

    def test_watchdog_restarts_on_resource_rebalance(self) -> None:
        text = (self.MCA / "AppleMcaSpeakerSafety.c").read_text(encoding="utf-8")
        start = text.split("NTSTATUS AppleMcaSafetyStart(", 1)[1]
        start = start.split("VOID AppleMcaSafetyStop(", 1)[0]
        reuse = start.split("if (Adapter->SafetyTimer != NULL) {", 1)[1]
        reuse = reuse.split("}", 1)[0]
        self.assertIn("WdfTimerStart(Adapter->SafetyTimer,", reuse)

    def test_only_one_function_writes_pwr_ctrl_active(self) -> None:
        """Taking an amplifier out of mute must have exactly one origin.

        This check used to be "no file may name PWR_CTRL_ACTIVE at all", which
        was the right invariant while there was no render path.  There is one
        now, so the invariant it is replaced by is narrower and stronger: the
        value may appear in exactly one place, inside the token-gated builder,
        and every other file must reach it through
        ntasi_tas2764_build_output_enable_script().

        A hit outside that one place is not necessarily a bug -- it is a line
        somebody must look at before it ships.  Narrow the exemption, do not
        widen the check.
        """
        # AppleAdmacCore.c is the pure ADMAC *register model*: it names both TX
        # and RX start registers because its job is to say which one applies to
        # a channel.  It contains no MMIO at all -- asserted below -- so naming
        # a register there cannot start anything.
        model = (self.MCA / "AppleAdmacCore.c").read_text(encoding="utf-8")
        self.assertNotRegex(
            model,
            r"Write32|Read32|WRITE_REGISTER|READ_REGISTER|volatile",
            "AppleAdmacCore.c gained hardware access; it is exempted from the "
            "playback-start check only because it had none",
        )

        offenders = []
        for path in sorted(self.MCA.glob("*.c")):
            if path.name in {"AppleAdmacCore.c", "AppleTas2764Core.c"}:
                continue
            for lineno, line in enumerate(
                path.read_text(encoding="utf-8").splitlines(), 1
            ):
                stripped = line.strip()
                if stripped.startswith(("*", "/*", "//")):
                    continue
                if "NTASI_TAS2764_PWR_CTRL_ACTIVE" in line:
                    offenders.append(f"{path.name}:{lineno}: {stripped}")
        self.assertEqual(
            offenders,
            [],
            "PWR_CTRL_ACTIVE is written outside the token-gated builder:\n  "
            + "\n  ".join(offenders),
        )

        # And inside AppleTas2764Core.c it may appear exactly once, in the
        # builder whose only caller is the output-enable entry point.
        core = (self.MCA / "AppleTas2764Core.c").read_text(encoding="utf-8")
        hits = [
            line.strip()
            for line in core.splitlines()
            if "NTASI_TAS2764_PWR_CTRL_ACTIVE" in line
            and not line.strip().startswith(("*", "/*", "//"))
        ]
        self.assertEqual(
            len(hits), 1,
            "PWR_CTRL_ACTIVE must have exactly one origin, found: " + repr(hits),
        )
        self.assertIn("ntasi_tas2764_build_output_enable_script", core)

    def test_output_enable_requires_a_token(self) -> None:
        """The one call that can be heard takes a render authorisation token.

        Checked by signature, not by inspection: a future edit that drops the
        parameter to "simplify" the call fails here.
        """
        header = (self.MCA / "AppleMcaAudio.h").read_text(encoding="utf-8")
        self.assertRegex(
            header,
            r"AppleMcaAmpOutputEnableAll\(PNTASI_MCA_ADAPTER Adapter,\s*"
            r"struct ntasi_mca_render_auth Auth\)",
            "AppleMcaAmpOutputEnableAll must take a render authorisation token",
        )
        amp = (self.MCA / "AppleMcaAmp.c").read_text(encoding="utf-8")
        self.assertIn("ntasi_mca_render_auth_valid(&Auth,", amp)

        # ...and the two ways to silence the amplifiers take no token, because
        # a trip could not be enforced if they did.
        self.assertRegex(
            header, r"AppleMcaAmpOutputDisableAll\(PNTASI_MCA_ADAPTER Adapter\)"
        )
        self.assertRegex(
            header, r"AppleMcaDmaStopRender\(PNTASI_MCA_ADAPTER Adapter\)"
        )

    def test_a_token_can_only_come_from_the_authoriser(self) -> None:
        """No file may construct a render token by any other means.

        The token is not a secret; it is an unforgeable-by-accident marker
        whose whole purpose is to make "I checked the supervisor" a value that
        has to be passed down the call chain.  That only holds while
        ntasi_mca_render_authorise() is the sole writer -- a memset, a brace
        initialiser or a field assignment anywhere else would produce one
        without asking anybody.
        """
        offenders = []
        for path in sorted(self.MCA.glob("*.c")):
            if path.name == "AppleMcaRenderCore.c":
                continue
            for lineno, line in enumerate(
                path.read_text(encoding="utf-8").splitlines(), 1
            ):
                stripped = line.strip()
                if stripped.startswith(("*", "/*", "//")):
                    continue
                # A declaration is fine; initialising or clearing one is not.
                if re.search(r"ntasi_mca_render_auth\s+\w+\s*=", line):
                    offenders.append(f"{path.name}:{lineno}: {stripped}")
                if re.search(
                    r"(RtlZeroMemory|memset)\s*\(\s*&?\w*[Aa]uth", line
                ):
                    offenders.append(f"{path.name}:{lineno}: {stripped}")
                if re.search(r"Auth(->|\.)(magic|minted_100ns)\s*=", line):
                    offenders.append(f"{path.name}:{lineno}: {stripped}")
        self.assertEqual(
            offenders,
            [],
            "a render token is constructed outside the authoriser:\n  "
            + "\n  ".join(offenders),
        )

        # And the authoriser itself is called from exactly one place, so the
        # gates in front of it cannot be checked in one file and acted on in
        # another.
        callers = []
        for path in sorted(self.MCA.glob("*.c")):
            if path.name == "AppleMcaRenderCore.c":
                continue
            for lineno, line in enumerate(
                path.read_text(encoding="utf-8").splitlines(), 1
            ):
                if "ntasi_mca_render_authorise(" in line and not line.strip().startswith(
                    ("*", "/*", "//")
                ):
                    callers.append(f"{path.name}:{lineno}")
        self.assertEqual(
            len(callers), 1,
            "ntasi_mca_render_authorise must have exactly one caller, found: "
            + repr(callers),
        )
        self.assertTrue(
            callers[0].startswith("AppleMcaRender.c:"),
            f"the authoriser's one caller moved to {callers[0]}",
        )

    def test_render_endpoint_is_not_published_without_the_opt_ins(self) -> None:
        """A speaker endpoint that cannot play is worse than none at all.

        Without the opt-ins the speakers would become the default playback
        device and everything on the machine would silently play into a
        supervisor that refuses to let it out -- which looks exactly like
        broken audio.
        """
        acx = (self.MCA / "AppleMcaAcxRender.c").read_text(encoding="utf-8")
        create = acx.index("AppleMcaAcxCreateRenderCircuit")
        allocate = acx.index("AcxCircuitInitAllocate", create)
        gate = acx.index("if (!Adapter->RenderPermitted)", create)
        self.assertLess(
            gate, allocate,
            "the render circuit is allocated before the opt-in is checked",
        )

    def test_bringup_phase_is_dry_run(self) -> None:
        """Phase 1: the pin path is not merely unused, it is not compiled in.

        NTASI_MCA_RENDER_PHASE decides whether the binary contains the write
        that sets PORT_ENABLES_TX_DATA and the call that takes the amplifiers
        to ACTIVE.  At DRY_RUN both are behind #if and neither exists in the
        image, so no runtime state can reach them.

        This is independent of NTASI_SPKSAFE_OUTPUT_AUTHORISED: that one pins
        the attenuation, this one decides whether the pins are connected at
        all.  Both default closed and each is its own reviewable change.
        """
        header = (self.MCA / "AppleMcaRenderCore.h").read_text(encoding="utf-8")
        self.assertRegex(
            header,
            r"#define\s+NTASI_MCA_RENDER_PHASE\s+NTASI_MCA_RENDER_PHASE_DRY_RUN\b",
            "NTASI_MCA_RENDER_PHASE must default to DRY_RUN",
        )
        for name in ("build-macos.sh", "AppleMcaAudio.inx", "AppleMcaRender.c",
                     "AppleMcaDma.c", "AppleMcaAudio.c", "AppleMcaAudio.h"):
            path = self.MCA / name
            if not path.is_file():
                continue
            text = path.read_text(encoding="utf-8")
            self.assertNotIn(
                "NTASI_MCA_RENDER_PHASE=", text,
                f"{name} overrides the bring-up phase",
            )
            self.assertNotIn(
                "DNTASI_MCA_RENDER_PHASE", text,
                f"{name} overrides the bring-up phase",
            )

    def test_the_pin_path_has_exactly_one_origin(self) -> None:
        """PORT_ENABLES_TX_DATA is set from one function with one caller.

        ntasi_mca_render_build_port_connect() is the only builder that can
        produce that write, and AppleMcaDmaConnectRenderPort() is its only
        caller.  The phase-1 port plan must not be able to reach it even by
        accident, which means TX_DATA cannot appear in the clocks plan at all.
        """
        core = (self.MCA / "AppleMcaRenderCore.c").read_text(encoding="utf-8")

        # The bit may be named in exactly two functions: the one that sets it
        # and the one that clears it.  Counting lines would be brittle; this
        # asserts where the name may appear, which is the property that
        # matters.
        connect = core.index("int ntasi_mca_render_build_port_connect")
        disable = core.index("void ntasi_mca_render_build_port_disable")
        allowed = [
            (connect, core.index("\n}\n", connect)),
            (disable, core.index("\n}\n", disable)),
        ]
        offenders = []
        for match in re.finditer(r"NTASI_MCA_PORT_ENABLES_TX_DATA", core):
            if not any(lo <= match.start() <= hi for lo, hi in allowed):
                line = core.count("\n", 0, match.start()) + 1
                offenders.append(f"AppleMcaRenderCore.c:{line}")
        self.assertEqual(
            offenders,
            [],
            "PORT_ENABLES_TX_DATA is named outside the connect/disable pair:\n  "
            + "\n  ".join(offenders),
        )

        # And no other source file may name it at all.
        for path in sorted(self.MCA.glob("*.c")) + sorted(self.MCA.glob("*.h")):
            if path.name.startswith("AppleMcaRenderCore.") or \
                    path.name == "AppleMcaCore.h":
                continue
            self.assertNotIn(
                "NTASI_MCA_PORT_ENABLES_TX_DATA",
                path.read_text(encoding="utf-8"),
                f"{path.name} names the pin-path bit directly",
            )

        callers = []
        for path in sorted(self.MCA.glob("*.c")):
            if path.name == "AppleMcaRenderCore.c":
                continue
            for lineno, line in enumerate(
                path.read_text(encoding="utf-8").splitlines(), 1
            ):
                if "ntasi_mca_render_build_port_connect(" in line and \
                        not line.strip().startswith(("*", "/*", "//")):
                    callers.append(f"{path.name}:{lineno}")
        self.assertEqual(
            len(callers), 1,
            "the pin-path connect must have exactly one caller, found: "
            + repr(callers),
        )
        self.assertTrue(callers[0].startswith("AppleMcaDma.c:"))

    def test_render_sources_are_in_the_cross_build(self) -> None:
        build = (self.MCA / "build-macos.sh").read_text(encoding="utf-8")
        for name in ("AppleMcaRenderCore.c", "AppleMcaRender.c",
                     "AppleMcaAcxRender.c"):
            self.assertIn(name, build, f"{name} is not in the cross-build")

    def test_safety_is_started_before_the_amps_are_touched(self) -> None:
        source = (self.MCA / "AppleMcaAudio.c").read_text(encoding="utf-8")
        start = source.index("AppleMcaSafetyStart(adapter)")
        probe = source.index("AppleMcaAmpProbeAll(adapter)")
        self.assertLess(
            start,
            probe,
            "the thermal supervisor must be started before any amplifier is "
            "probed or powered",
        )

    def test_safety_sources_are_in_the_cross_build(self) -> None:
        build = (self.MCA / "build-macos.sh").read_text(encoding="utf-8")
        self.assertIn("AppleSpeakerSafetyCore.c", build)
        self.assertIn("AppleMcaSpeakerSafety.c", build)

    def test_safety_tests_are_in_the_host_suite(self) -> None:
        runner = (self.MCA / "tests/run-host-tests.sh").read_text(encoding="utf-8")
        self.assertIn("AppleSpeakerSafetyCoreTests.c", runner)


if __name__ == "__main__":
    unittest.main()
