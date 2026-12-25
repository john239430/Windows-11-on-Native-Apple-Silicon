#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Every KMDF driver's INF must register the KMDF binding its image requests.

MEASURED, 2026-07-31: AppleBcmWifi sat at CM_PROB_FAILED_ADD (0x1F) with
problem status 0xC00000BB (STATUS_NOT_SUPPORTED) and
ERROR_SERVICE_NEVER_STARTED, i.e. the image never finished loading.  That is
what a failed WDF bind looks like from the outside, and auditing the tree for
it found sixteen drivers -- AppleDart among them -- that call WdfDriverCreate,
link wdfdriverentry.lib and import WDFLDR.SYS, but whose INX has no
``[<Install>.NT.Wdf] / KmdfService`` directive at all.

Without that directive SetupAPI never creates
``HKLM\\SYSTEM\\CurrentControlSet\\Services\\<Service>\\Parameters\\Wdf``, and
WdfLdr has nothing to bind the image against, so the driver cannot load however
correct its code is.  This test makes that class of defect impossible to ship
again, and pins the requested version against the version the build actually
compiles, since a mismatch fails exactly the same way.

Deliberate exemptions are listed in EXEMPT with the reason; adding one requires
saying why the driver is not a KMDF client at load time.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
DRIVERS = REPO / "drivers"

#: driver -> why it legitimately has no [.Wdf] section.
EXEMPT = {
    # AppleIsp is an AVStream/KS minidriver: its INF-visible entry point is
    # KsInitializeDriver, and its .inx carries a comment saying the omission is
    # deliberate.  It still calls WdfDriverCreate, so if it is ever deployed
    # this exemption must be re-examined rather than trusted.
    "AppleIsp": "AVStream/KS minidriver; omission documented in its own .inx",
    # AppleDisplayExtIdd is a UMDF 2.33 + IddCx 1.8 indirect display driver:
    # its .inx binds through UmdfService/UmdfLibraryVersion, not the KMDF
    # KmdfService triple this test checks for.
    "AppleDisplayExtIdd": "UMDF/IddCx indirect display; binds via UmdfService",
}

#: Drivers that have the AppleDart defect and are NOT yet fixed.
#:
#: This is a ratchet, not an excuse.  None of these is deployed on the J414s
#: today, so fixing them blind -- without a build whose compiled KMDF version
#: can be read back out of the image, and without a boot to confirm it -- would
#: be guessing.  The list is exact: adding a driver to the broken set fails
#: this test, and so does fixing one without deleting it from here.  Every
#: entry needs the same three lines AppleDart got, with the version taken from
#: that driver's own build script.
KNOWN_UNREGISTERED = {
    "AppleClk", "AppleDapf", "AppleEfuse",
    "AppleGpio", "AppleI2c", "AppleMesaBio", "ApplePcie", "ApplePmgr",
    "AppleSio", "AppleSpmi", "AppleTypeC", "AppleUart",
    "AppleUsbDwc3", "AppleWdt",
}


def _kmdf_drivers() -> list[tuple[str, Path]]:
    """Drivers whose own C code calls WdfDriverCreate."""
    found = []
    for inx in sorted(DRIVERS.glob("*/*.inx")):
        name = inx.parent.name
        if inx.stem != name:
            continue
        if not any("WdfDriverCreate" in source.read_text(
                encoding="utf-8", errors="replace")
                for source in inx.parent.glob("*.c")):
            continue
        found.append((name, inx))
    return found


class KmdfInfBindingTests(unittest.TestCase):
    def test_every_kmdf_driver_declares_a_wdf_section(self) -> None:
        missing = []
        for name, inx in _kmdf_drivers():
            if name in EXEMPT:
                continue
            text = inx.read_text(encoding="utf-8")
            has_section = re.search(r"^\[[^\]]+\.Wdf\]\s*$", text,
                                    re.MULTILINE) is not None
            has_service = re.search(r"^\s*KmdfService\s*=", text,
                                    re.MULTILINE) is not None
            has_version = re.search(r"^\s*KmdfLibraryVersion\s*=", text,
                                    re.MULTILINE) is not None
            if not (has_section and has_service and has_version):
                missing.append(name)
        self.assertEqual(
            set(missing), KNOWN_UNREGISTERED,
            "the set of drivers that call WdfDriverCreate but never register a "
            "KMDF binding changed. A driver added here cannot be loaded by "
            "WdfLdr at all; one removed must also be removed from "
            "KNOWN_UNREGISTERED.")

    def test_kmdf_service_names_match_the_added_service(self) -> None:
        """KmdfService must name the service AddService actually creates.

        A typo here is silent: SetupAPI writes Parameters\\Wdf under a service
        that does not exist and the real one stays unregistered.
        """
        for name, inx in _kmdf_drivers():
            if name in EXEMPT:
                continue
            text = inx.read_text(encoding="utf-8")
            if not re.search(r"^\s*KmdfService\s*=", text, re.MULTILINE):
                continue
            services = {
                match.group(1)
                for match in re.finditer(r"^\s*AddService\s*=\s*([^,\s]+)",
                                         text, re.MULTILINE)
            }
            declared = {
                match.group(1)
                for match in re.finditer(r"^\s*KmdfService\s*=\s*([^,\s]+)",
                                         text, re.MULTILINE)
            }
            self.assertTrue(declared, f"{name} declares no KmdfService")
            self.assertTrue(
                declared <= services,
                f"{name}: KmdfService names {sorted(declared - services)} "
                f"but AddService creates {sorted(services)}")

    def test_kmdf_sections_referenced_by_name_exist(self) -> None:
        for name, inx in _kmdf_drivers():
            if name in EXEMPT:
                continue
            text = inx.read_text(encoding="utf-8")
            for match in re.finditer(
                    r"^\s*KmdfService\s*=\s*[^,]+,\s*(\S+)\s*$", text,
                    re.MULTILINE):
                section = match.group(1)
                self.assertRegex(
                    text, rf"(?m)^\[{re.escape(section)}\]\s*$",
                    f"{name}: KmdfService points at [{section}], which the "
                    f"INX never defines")

    def test_requested_version_matches_what_the_build_compiles(self) -> None:
        """INF KmdfLibraryVersion must equal the build's KMDF_VERSION_*.

        The image's bind info carries the compiled version; the INF registers
        the version SetupAPI records.  WdfLdr compares them, so a mismatch is
        the same STATUS_NOT_SUPPORTED as a missing section.
        """
        checked = 0
        for name, inx in _kmdf_drivers():
            if name in EXEMPT:
                continue
            script = REPO / "tools" / "internal" / "driver" / (
                "build-" + re.sub(r"(?<!^)(?=[A-Z0-9])", "-", name).lower()
                + "-macos.sh")
            if not script.exists():
                continue
            build = script.read_text(encoding="utf-8")
            major = re.search(r"KMDF_VERSION_MAJOR=(\d+)", build)
            minor = re.search(r"KMDF_VERSION_MINOR=(\d+)", build)
            if not (major and minor):
                continue
            compiled = f"{major.group(1)}.{minor.group(1)}"
            declared = {
                match.group(1) for match in re.finditer(
                    r"^\s*KmdfLibraryVersion\s*=\s*(\S+)\s*$", inx.read_text(
                        encoding="utf-8"), re.MULTILINE)
            }
            if not declared:
                continue
            self.assertEqual(
                declared, {compiled},
                f"{name}: INX declares KmdfLibraryVersion {sorted(declared)} "
                f"but {script.name} compiles KMDF {compiled}")
            checked += 1
        self.assertGreater(checked, 0, "no driver build script was checked")

    def test_apple_dart_specifically_binds_kmdf(self) -> None:
        """The regression this file was written for.

        AppleDart.sys imports WdfVersionBind from WDFLDR.SYS and its image
        carries the wide string "KmdfLibrary" with version 1.33; its INX must
        register that binding or ACPI\\NTAS0011 can never start.
        """
        text = (DRIVERS / "AppleDart/AppleDart.inx").read_text(encoding="utf-8")
        self.assertIn("[AppleDart_Install.NT.Wdf]", text)
        self.assertIn("KmdfService = AppleDart, AppleDart_WdfSection", text)
        self.assertIn("[AppleDart_WdfSection]", text)
        self.assertIn("KmdfLibraryVersion = 1.33", text)


class WifiCxInfPlumbingTests(unittest.TestCase):
    """A WiFiCx miniport must pull in the inbox virtual WiFi bus.

    MEASURED 2026-07-31: AppleBcmWifi failed in EvtDeviceAdd (no start
    telemetry was ever written, and PrepareHardware publishes on every exit
    path), with the only substantive call there being WifiDeviceInitialize.
    Its INX had no Include/Needs against netvwifibus.inf at all.

    Section names are anchored to the WDK's own OneCoreUAP component manifest
    on this build host, not to documentation:

        netvwifibus.inf,VWiFiBus:15,VWiFiBus.CopyFiles:1,
        VWiFiBus.PnPFilterRegistration:3
    """

    INX = DRIVERS / "AppleBcmWifi/AppleBcmWifi.inx"

    def test_driver_is_still_a_wificx_client(self) -> None:
        source = (DRIVERS / "AppleBcmWifi/AppleBcmWifi.c").read_text(
            encoding="utf-8")
        self.assertIn("WifiDeviceInitConfig", source)
        self.assertIn("WifiDeviceInitialize", source)
        self.assertIn("NetDeviceInitConfig", source)

    def test_every_install_section_pulls_in_the_vwifi_bus(self) -> None:
        text = self.INX.read_text(encoding="utf-8")
        sections = re.split(r"^\[([^\]]+)\]\s*$", text, flags=re.MULTILINE)
        bodies = dict(zip(sections[1::2], sections[2::2]))
        install = [name for name in bodies
                   if re.fullmatch(r"\w+_Install\.NT", name)]
        services = [name for name in bodies
                    if re.fullmatch(r"\w+_Install\.NT\.Services", name)]
        self.assertTrue(install and services)
        for name in install:
            self.assertIn("netvwifibus.inf", bodies[name], name)
            self.assertIn("VWiFiBus.CopyFiles", bodies[name], name)
        for name in services:
            self.assertIn("netvwifibus.inf", bodies[name], name)
            self.assertIn("VWiFiBus.Services", bodies[name], name)

    def test_the_anchor_for_those_section_names_is_recorded(self) -> None:
        """The provenance comment must survive; it is the whole justification."""
        text = self.INX.read_text(encoding="utf-8")
        self.assertIn("OneCoreUAP.ias", text)
        self.assertIn(
            "netvwifibus.inf,VWiFiBus:15,VWiFiBus.CopyFiles:1,"
            "VWiFiBus.PnPFilterRegistration:3", text)

    def test_add_device_records_a_breadcrumb_on_every_failure(self) -> None:
        """A pre-PrepareHardware failure must stop being invisible.

        Start telemetry needs a WDFDEVICE, and the two calls most likely to
        fail run before WdfDeviceCreate, so the breadcrumb has to go through
        WdfDriverOpenParametersRegistryKey instead.
        """
        source = (DRIVERS / "AppleBcmWifi/AppleBcmWifi.c").read_text(
            encoding="utf-8")
        self.assertIn("WdfDriverOpenParametersRegistryKey", source)
        add_device = source[source.index("AppleBcmWifiEvtDeviceAdd(WDFDRIVER"):]
        add_device = add_device[:add_device.index("\n/* ====")]
        for step in ("ADD_STEP_ENTERED",
                     "ADD_STEP_NET_DEVICE_INIT_CONFIG",
                     "ADD_STEP_WIFI_DEVICE_INIT_CONFIG",
                     "ADD_STEP_DEVICE_CREATE",
                     "ADD_STEP_INTERRUPT_CREATE",
                     "ADD_STEP_WIFI_DEVICE_INITIALIZE",
                     "ADD_STEP_COMPLETE"):
            self.assertIn(step, add_device, step)
        # Every early `return status;` in EvtDeviceAdd must be preceded by a
        # breadcrumb, or the invisible-failure hole reopens.
        returns = add_device.count("return status;")
        records = add_device.count("AppleBcmWifiRecordAddDeviceStep(")
        self.assertGreaterEqual(
            records, returns,
            "an EvtDeviceAdd failure path returns without a breadcrumb")


if __name__ == "__main__":
    unittest.main()
