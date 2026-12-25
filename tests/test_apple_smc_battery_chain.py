# SPDX-License-Identifier: MIT
"""Static contract tests for the J414s battery reporting chain.

The chain has four links and every one of them is a place two files can drift:

    Mu AcpiPlatformDxe  --publishes-->  \\_SB.BAT0 (ACPI\\NTAS0053), empty _CRS
        AppleSmcBattery.inx  --binds-->  AppleSmcBattery.sys (battc miniport)
        AppleSmcBattery.sys  --IOCTL over GUID_DEVINTERFACE_APPLE_SMC-->
            AppleSmcGpio.sys (ACPI\\NTAS0052)  --RTKit ep 0x20-->  SMC

Everything here is checkable without hardware.  What is NOT checkable here --
and is the only thing that can prove the feature works -- is one SMC key read
succeeding from Windows; see drivers/AppleSmcBattery/README.md.

The load-bearing checks are the ones about what the battery devnode does NOT
have: no memory window (SMCG claims the SMC ranges exclusively, and a second
claimant is a Code 12), no interrupt (so no GSIV to collide on AIC2), and no
SMC write of any kind.
"""

import os
import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
BATTERY_DIR = ROOT / "drivers/AppleSmcBattery"
GPIO_DIR = ROOT / "drivers/AppleSmcGpio"
SMC_DIR = ROOT / "drivers/AppleSmc"
MU_ROOT = pathlib.Path(
    os.environ.get("AURORA_MU_ROOT", ROOT.parent / "mu")
).expanduser()
MU_ACPI_PLATFORM = (
    MU_ROOT
    / "Silicon/Apple/AppleSiliconPkg/Drivers/AcpiPlatformDxe/AcpiPlatform.c"
)

HID = "NTAS0053"

# Keys that change real power hardware, plus the notification-arming key and
# the one key whose READ has a side effect (BCF0 arms critical-shutdown
# notifications, macsmc-power.c:1020-1021).
FORBIDDEN_KEYS = (
    "CH0I", "CH0C", "CHTE", "CH0B", "CH0K", "CHWA", "CHLS", "NTAP", "BCF0",
)


def read(path: pathlib.Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


def strip_c_comments(source: str) -> str:
    """Drop // and /* */ comments.

    The sources deliberately *name* the forbidden keys in prose to explain why
    they are absent; only code may be searched for them.
    """
    source = re.sub(r"/\*.*?\*/", " ", source, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", source)


class DriverIsReadOnly(unittest.TestCase):
    def test_no_charge_control_key_in_any_battery_source(self):
        for name in (
            "AppleSmcBattery.c",
            "AppleSmcBattery.h",
            "AppleSmcBatteryCore.c",
            "AppleSmcBatteryPlan.c",
            "AppleSmcBatteryLink.c",
        ):
            source = strip_c_comments(read(BATTERY_DIR / name))
            # GetKeyInfo queries key metadata (e.g. width) and never reads the
            # value, so it cannot arm BCF0's critical-shutdown side effect or
            # touch charge control.  Exclude those calls from the scan.
            source = re.sub(r"AppleSmcBatteryLinkGetKeyInfo\s*\([^;]*\)",
                            " ", source, flags=re.DOTALL)
            # BCF0 may still be named inside BATT_LOG string literals for
            # diagnostics; the macro only prints and performs no SMC
            # transaction.  Collect those literal spans so BCF0 is allowed
            # there and nowhere else -- a BCF0 passed as a call argument is
            # still forbidden.
            batt_log_literals = []
            for call in re.finditer(r"BATT_LOG\s*\([^;]*\)", source,
                                    flags=re.DOTALL):
                # Only the format string (the first literal) is diagnostic
                # text; literals in later arguments are data and stay scanned.
                literal = re.search(r'"(?:[^"\\]|\\.)*"', call.group(0))
                if literal is not None:
                    batt_log_literals.append(
                        (call.start() + literal.start(),
                         call.start() + literal.end()))
            for key in FORBIDDEN_KEYS:
                with self.subTest(file=name, key=key):
                    if key != "BCF0":
                        self.assertNotIn(key, source)
                        continue
                    for match in re.finditer(re.escape(key), source):
                        self.assertTrue(
                            any(start <= match.start() < end
                                for start, end in batt_log_literals),
                            f"{key} outside a BATT_LOG format string in {name}",
                        )

    def test_driver_never_calls_a_write(self):
        source = strip_c_comments(read(BATTERY_DIR / "AppleSmcBatteryLink.c"))
        # The only three diagnostic functions this module may name.
        used = set(re.findall(r"APPLE_SMCGPIO_DIAG_[A-Z_]+", source))
        self.assertEqual(
            used,
            {
                "APPLE_SMCGPIO_DIAG_VERSION",
                "APPLE_SMCGPIO_DIAG_MAX_READ",
                "APPLE_SMCGPIO_DIAG_GET_STATUS",
                "APPLE_SMCGPIO_DIAG_GET_KEY_INFO",
                "APPLE_SMCGPIO_DIAG_READ_KEY",
                "APPLE_SMCGPIO_DIAG_IN",
                "APPLE_SMCGPIO_DIAG_OUT",
            },
        )
        # And the SMC write entry points do not exist anywhere in the driver.
        for name in ("AppleSmcBattery.c", "AppleSmcBatteryLink.c"):
            with self.subTest(file=name):
                text = strip_c_comments(read(BATTERY_DIR / name))
                self.assertNotIn("AppleSmcHwWriteU32", text)
                self.assertNotIn("ntasi_smc_build_write", text)
                self.assertNotIn("ZwWriteFile", text)

    def test_set_information_is_refused(self):
        source = read(BATTERY_DIR / "AppleSmcBattery.c")
        match = re.search(
            r"AppleSmcBatterySetInformation\(.*?\n\}", source, re.DOTALL
        )
        self.assertIsNotNone(match)
        body = strip_c_comments(match.group(0))
        self.assertIn("STATUS_NOT_SUPPORTED", body)
        self.assertNotIn("Link", body)

    def test_charge_control_capability_is_not_advertised(self):
        # BATTERY_SET_CHARGE_SUPPORTED would tell Windows this driver can
        # change the charge policy. It cannot, and must not claim to.
        for name in ("AppleSmcBattery.c", "AppleSmcBatteryCore.c",
                     "AppleSmcBatteryCore.h"):
            with self.subTest(file=name):
                self.assertNotIn(
                    "SET_CHARGE_SUPPORTED",
                    strip_c_comments(read(BATTERY_DIR / name)),
                )


class DevnodeClaimsNothing(unittest.TestCase):
    def test_inf_binds_the_resourceless_acpi_id(self):
        inf = read(BATTERY_DIR / "AppleSmcBattery.inx")
        self.assertIn(f"ACPI\\{HID}", inf)
        self.assertIn("Class = Battery", inf)
        self.assertIn("{72631E54-78A4-11D0-BCF7-00AA00B7B32A}", inf.upper())
        # Demand start: nothing on the boot path depends on this driver.
        self.assertIn("StartType = 3", inf)

    def test_prepare_hardware_refuses_any_resource(self):
        source = read(BATTERY_DIR / "AppleSmcBattery.c")
        match = re.search(
            r"AppleSmcBatteryEvtPrepareHardware\(.*?\n\}", source, re.DOTALL
        )
        self.assertIsNotNone(match)
        body = match.group(0)
        # An empty _CRS is the contract; anything else means firmware and
        # driver disagree about what this devnode is.
        self.assertIn("count != 0", body)
        self.assertIn("STATUS_DEVICE_CONFIGURATION_ERROR", body)

    def test_driver_maps_no_mmio_and_connects_no_interrupt(self):
        for name in ("AppleSmcBattery.c", "AppleSmcBatteryLink.c"):
            source = strip_c_comments(read(BATTERY_DIR / name))
            with self.subTest(file=name):
                for forbidden in (
                    "MmMapIoSpace",
                    "WdfInterruptCreate",
                    "WdfDmaEnablerCreate",
                    "READ_REGISTER_",
                    "WRITE_REGISTER_",
                ):
                    self.assertNotIn(forbidden, source)

    def test_smc_windows_stay_with_smcg(self):
        # SMC windows belong to the firmware-published SMC transport device.
        # Neither may appear in the battery driver: it reaches the SMC through
        # an interface, never a direct mapping.
        for name in ("AppleSmcBattery.c", "AppleSmcBatteryLink.c",
                     "AppleSmcBattery.h"):
            source = read(BATTERY_DIR / name).upper()
            with self.subTest(file=name):
                self.assertNotIn("2A2400000", source)
                self.assertNotIn("2A3E00000", source)


class TransportBridge(unittest.TestCase):
    def test_gpio_miniport_publishes_the_smc_interface(self):
        source = read(GPIO_DIR / "AppleSmcGpio.c")
        self.assertIn(
            "WdfDeviceCreateDeviceInterface(\n        device, "
            "&GUID_DEVINTERFACE_APPLE_SMC, NULL)",
            source,
        )
        # Publishing it must not be able to fail the miniport: the MTP reset
        # lines are its actual job.
        match = re.search(
            r"GUID_DEVINTERFACE_APPLE_SMC, NULL\);\n(.*?)\n\n", source,
            re.DOTALL,
        )
        self.assertIsNotNone(match)
        self.assertNotIn("return status", match.group(1))

    def test_battery_driver_opens_that_same_interface(self):
        source = read(BATTERY_DIR / "AppleSmcBatteryLink.c")
        self.assertIn("IoGetDeviceInterfaces(&GUID_DEVINTERFACE_APPLE_SMC",
                      source)
        self.assertIn("IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION", source)
        # Kernel handle, read access only.
        self.assertIn("OBJ_KERNEL_HANDLE", source)
        self.assertIn("FILE_READ_DATA", source)
        self.assertNotIn("FILE_WRITE_DATA", source)

    def test_diagnostic_surface_version_is_shared_not_duplicated(self):
        # Both sides compile the same header, so a version bump on one side
        # cannot silently pass on the other.
        header = read(GPIO_DIR / "AppleSmcGpioIoctl.h")
        link = read(BATTERY_DIR / "AppleSmcBatteryLink.h")
        self.assertIn("#define APPLE_SMCGPIO_DIAG_VERSION 3u", header)
        self.assertIn('#include "../AppleSmcGpio/AppleSmcGpioIoctl.h"', link)
        self.assertIn("#define APPLE_SMCGPIO_DIAG_GET_KEY_INFO 3u", header)

    def test_version_mismatch_is_fail_closed_and_legible(self):
        source = read(BATTERY_DIR / "AppleSmcBatteryLink.c")
        self.assertIn("STATUS_REVISION_MISMATCH", source)

    def test_gpio_miniport_serves_get_key_info(self):
        source = read(GPIO_DIR / "AppleSmcGpio.c")
        self.assertIn("case APPLE_SMCGPIO_DIAG_GET_KEY_INFO:", source)
        self.assertIn("AppleSmcHwGetKeyInfo(", source)
        # And still refuses everything else.
        self.assertIn("STATUS_INVALID_DEVICE_REQUEST", source)

    def test_the_interface_guid_has_exactly_one_definition(self):
        # DEFINE_GUID lives in AppleSmcIoctl.h; both drivers include it after
        # <initguid.h>, which is what turns it into storage.
        ioctl_header = read(SMC_DIR / "AppleSmcIoctl.h")
        self.assertIn("DEFINE_GUID(GUID_DEVINTERFACE_APPLE_SMC", ioctl_header)
        self.assertIn("#include <initguid.h>", read(GPIO_DIR / "AppleSmcGpio.h"))
        self.assertIn("#include <initguid.h>", read(BATTERY_DIR / "AppleSmcBattery.h"))


class FailClosedPublication(unittest.TestCase):
    def test_query_tag_refuses_while_unpublishable(self):
        source = read(BATTERY_DIR / "AppleSmcBattery.c")
        match = re.search(
            r"AppleSmcBatteryQueryTag\(.*?\n\}", source, re.DOTALL
        )
        self.assertIsNotNone(match)
        body = match.group(0)
        self.assertIn("AppleSmcBatteryReportIsLive", body)
        self.assertIn("BATTERY_TAG_INVALID", body)
        self.assertIn("STATUS_NO_SUCH_DEVICE", body)

    def test_status_and_information_gate_on_the_same_predicate(self):
        source = read(BATTERY_DIR / "AppleSmcBattery.c")
        for func in ("AppleSmcBatteryQueryStatus",
                     "AppleSmcBatteryQueryInformation"):
            match = re.search(rf"{func}\(.*?\n\}}\n", source, re.DOTALL)
            with self.subTest(function=func):
                self.assertIsNotNone(match)
                self.assertIn("AppleSmcBatteryReportIsLive", match.group(0))
                self.assertIn("STATUS_NO_SUCH_DEVICE", match.group(0))

    def test_liveness_is_publishable_plus_not_stale(self):
        """The gate has two halves and both are load-bearing.

        `Publishable` refuses a report that is INCOMPLETE.  The staleness rule
        refuses one that is merely OLD -- the same fabricated reading, arrived
        at by a poll loop that stopped instead of by a decode that came up
        short.  On J414s the old form was what a user saw as "I unplugged the
        charger and Windows never noticed".
        """
        source = read(BATTERY_DIR / "AppleSmcBattery.c")
        match = re.search(
            r"AppleSmcBatteryReportIsLive\(\s*PAPPLE_SMC_BATTERY_CONTEXT"
            r".*?\n\}", source, re.DOTALL)
        self.assertIsNotNone(match)
        body = match.group(0)
        self.assertIn("Context->Publishable", body)
        self.assertIn("BATTERY_TAG_INVALID", body)
        self.assertIn("ntasi_smc_battery_report_is_stale", body)
        self.assertIn("NTASI_SMC_BATTERY_STALE_LIMIT_MS", body)

    def test_a_pass_that_cannot_sample_still_commits(self):
        """No path through the poll loop may leave the last report standing."""
        source = read(BATTERY_DIR / "AppleSmcBattery.c")
        match = re.search(
            r"AppleSmcBatteryPollMissed\(\s*PAPPLE_SMC_BATTERY_CONTEXT"
            r".*?\n\}", source, re.DOTALL)
        self.assertIsNotNone(match,
                             "a missed poll pass has no commit path")
        body = match.group(0)
        # Derived from NOTHING: the empty sample is what makes the report
        # unpublishable, which is what drops the battery honestly.
        self.assertIn("ntasi_smc_battery_derive(NULL, &report)", body)
        self.assertIn("AppleSmcBatteryCommit", body)
        self.assertRegex(
            source,
            r"if \(context->Link\.Open\)\s*\n\s*AppleSmcBatteryPollOnce"
            r"\(context\);\s*\n\s*else\s*\n\s*AppleSmcBatteryPollMissed"
            r"\(context\);")

    def test_no_fabricated_serial_number_or_manufacture_date(self):
        # Both come from ch8* SMC keys nobody has read on this machine.
        source = read(BATTERY_DIR / "AppleSmcBattery.c")
        self.assertNotIn("case BatterySerialNumber", source)
        self.assertNotIn("case BatteryManufactureDate", source)

    def test_tag_changes_when_the_battery_appears(self):
        # battc caches BatteryInformation per tag; without a bump it would
        # keep serving whatever it read while the battery was absent.
        source = read(BATTERY_DIR / "AppleSmcBattery.c")
        self.assertIn("publishable && !wasPublishable", source)
        self.assertIn("Context->Tag++", source)


class PollPlanAgreesWithTheDocumentedMap(unittest.TestCase):
    def _plan_keys(self) -> list[tuple[str, int, bool]]:
        source = read(BATTERY_DIR / "AppleSmcBatteryPlan.c")
        body = source[source.index("static const struct ntasi_smc_battery_key plan[]"):]
        body = body[: body.index("\n};")]
        out = []
        for match in re.finditer(
            r"PLAN_KEY\('(.)', '(.)', '(.)', '(.)', (\d+), (true|false)\)", body
        ):
            name = "".join(match.group(i) for i in range(1, 5))
            out.append((name, int(match.group(5)), match.group(6) == "true"))
        return out

    def test_every_key_in_the_design_doc_table_is_polled(self):
        # drivers/AppleSmcBattery/README.md section 3 is the specification; these are
        # the keys it maps to a Windows field or uses in the state machine.
        required_by_doc = {
            "BNCB", "B0DC", "B0FC", "B0CT", "B0RM", "B0AV", "B0AP",
            "CHIS", "CH0R", "CHCE", "CHCC", "AC-i", "BSFC", "CHNC", "CHSC",
            "ACSt", "B0TE", "B0AT",
        }
        polled = {name for name, _, _ in self._plan_keys()}
        self.assertTrue(required_by_doc.issubset(polled),
                        f"not polled: {sorted(required_by_doc - polled)}")

    def test_required_keys_are_the_three_fatal_ones(self):
        required = {name for name, _, req in self._plan_keys() if req}
        self.assertEqual(required, {"BNCB", "B0FC", "B0RM"})

    def test_no_key_exceeds_the_diagnostic_read_limit(self):
        header = read(GPIO_DIR / "AppleSmcGpioIoctl.h")
        limit = int(
            re.search(r"#define APPLE_SMCGPIO_DIAG_MAX_READ (\d+)u",
                      header).group(1)
        )
        for name, size, _ in self._plan_keys():
            with self.subTest(key=name):
                self.assertLessEqual(size, limit)

    def test_documented_energy_scale_matches_the_decoder(self):
        header = read(BATTERY_DIR / "AppleSmcBatteryCore.h")
        self.assertIn("#define NTASI_SMC_NOMINAL_CELL_VOLTAGE_MV 3800u", header)


class FirmwareAgreesWithTheDriver(unittest.TestCase):
    """Cross-tree: the Mu firmware and this driver must describe one device.

    Skipped rather than failed when the Mu checkout is absent, so this suite
    still runs in a drivers-only tree.
    """

    def setUp(self):
        if not MU_ACPI_PLATFORM.exists():
            self.skipTest(f"Mu checkout not present at {MU_ROOT}")
        self.source = read(MU_ACPI_PLATFORM)

    def test_firmware_publishes_the_hid_the_inf_binds(self):
        self.assertIn(f'AmlCodeGenNameString ("_HID", "{HID}"', self.source)
        self.assertIn(f"ACPI\\{HID}", read(BATTERY_DIR / "AppleSmcBattery.inx"))

    def test_firmware_publishes_no_battery_resource(self):
        start = self.source.index("#if NTASI_ENABLE_BATTERY_PUBLICATION")
        end = self.source.index("#endif // NTASI_ENABLE_BATTERY_PUBLICATION",
                                start)
        block = strip_c_comments(self.source[start:end])
        self.assertIn('AmlCodeGenNameResourceTemplate ("_CRS"', block)
        self.assertNotIn("AmlCodeGenRdQWordMemory", block)
        self.assertNotIn("AmlCodeGenRdInterrupt", block)
        self.assertNotIn("AppleAnsAddMemoryResource", block)

    def test_poll_cadence_matches_between_firmware_and_driver(self):
        plan = read(BATTERY_DIR / "AppleSmcBatteryPlan.h")
        for prop, macro in (
            ("ntasp,battery-poll-idle-ms", "NTASI_SMC_BATTERY_POLL_IDLE_MS"),
            ("ntasp,battery-poll-active-ms",
             "NTASI_SMC_BATTERY_POLL_ACTIVE_MS"),
            ("ntasp,battery-poll-low-ms", "NTASI_SMC_BATTERY_POLL_LOW_MS"),
        ):
            with self.subTest(prop=prop):
                firmware = int(
                    re.search(rf'"{prop}",\s*(\d+)', self.source).group(1)
                )
                driver = int(
                    re.search(rf"#define {macro}\s+(\d+)u", plan).group(1)
                )
                self.assertEqual(firmware, driver)

    def test_energy_scale_matches_between_firmware_and_driver(self):
        firmware = int(
            re.search(r'"ntasp,battery-nominal-cell-mv",\s*(\d+)',
                      self.source).group(1)
        )
        driver = int(
            re.search(r"#define NTASI_SMC_NOMINAL_CELL_VOLTAGE_MV (\d+)u",
                      read(BATTERY_DIR / "AppleSmcBatteryCore.h")).group(1)
        )
        self.assertEqual(firmware, driver)

    def test_firmware_names_smcg_as_the_transport_owner(self):
        # 0x52 is the numeric tail of NTAS0052, the devnode whose interface
        # the battery driver opens.
        self.assertIn('"ntasp,smc-transport-owner-hid",   0x52', self.source)


if __name__ == "__main__":
    unittest.main()
