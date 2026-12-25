#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Static contract for the physical BCM4388 endpoint MSI policy."""

from __future__ import annotations

from pathlib import Path
import unittest


REPO = Path(__file__).resolve().parents[1]
DRIVERS = (
    "AppleBcmWifi/AppleBcmWifi.inx",
    "AppleBcmBluetooth/AppleBcmBluetooth.inx",
)


class AppleBcmMsiPolicyTests(unittest.TestCase):
    def test_only_synthetic_transport_requests_one_all_active_msi(self) -> None:
        for relative in DRIVERS:
            with self.subTest(driver=relative):
                source = (REPO / "drivers" / relative).read_text(encoding="utf-8")
                self.assertEqual(source.count("[Physical_Install.NT.HW]"), 1)
                self.assertEqual(source.count("[Synthetic_Install.NT.HW]"), 1)
                # THE PHYSICAL PATH NOW NEEDS MSI TOO.
                #
                # This assertion used to be the inverse: the physical install
                # section was required NOT to reference Device_InterruptPolicy,
                # because the physical path was gated off and its ISR was
                # deliberately fail-closed (it returned FALSE unconditionally),
                # so requesting an MSI would only have connected an interrupt
                # nothing could service.
                #
                # Both wireless drivers now have real, measured ISRs, and MSI is
                # the delivery mechanism they need:
                #   - Wi-Fi identifies/masks/acks via the PCIe2 core's
                #     MAILBOXINT/MAILBOXMASK pair, selected from the live core
                #     revision.
                #   - Bluetooth has no status/mask/ack register at all, which is
                #     precisely why its reference driver refuses line-based
                #     interrupts; it therefore *requires* MSI.
                # MEASURED: the Wi-Fi function's MSI capability advertises 32
                # messages with 64-bit addressing, so there is no device-side
                # obstacle.
                #
                # So BOTH install sections must carry the policy, and there is
                # one shared [Device_InterruptPolicy] section: 3 references
                # total (two AddReg uses + the section header).
                hw_sections = [
                    line.strip()
                    for line in source.splitlines()
                    if line.strip().startswith("[") and line.strip().endswith(".NT.HW]")
                ]
                self.assertGreaterEqual(len(hw_sections), 2)
                self.assertEqual(
                    source.count("Device_InterruptPolicy"), len(hw_sections) + 1
                )
                self.assertEqual(source.count("[Device_InterruptPolicy]"), 1)
                for sec in hw_sections:
                    body = source.split(sec, 1)[1].split("[", 1)[0]
                    self.assertIn("Device_InterruptPolicy", body)
                self.assertIn(
                    '"Interrupt Management\\MessageSignaledInterruptProperties",'
                    '"MSISupported",0x00010001,1',
                    source,
                )
                self.assertIn(
                    '"Interrupt Management\\MessageSignaledInterruptProperties",'
                    '"MessageNumberLimit",0x00010001,1',
                    source,
                )
                self.assertIn(
                    '"Interrupt Management\\Affinity Policy","DevicePolicy",'
                    "0x00010001,3",
                    source,
                )
                self.assertNotIn("MessageNumberLimit\",0x00010001,32", source)


if __name__ == "__main__":
    unittest.main()
