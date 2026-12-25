#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Tests for tools/decode-apple-mca-render-snapshot.py.

The decoder is the instrument speaker bring-up phase 1 is judged with, so what
matters is that it says NO in every case where the data is wrong -- not that it
prints nicely.  Each test builds a synthetic snapshot with the decoder's own
compiled layout, so a struct change moves the fixtures and the assertions
together and neither can drift from the header.

Nothing here touches hardware.
"""

from __future__ import annotations

import importlib.util
import os
import struct
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL = os.path.join(REPO, "tools", "decode-apple-mca-render-snapshot.py")


def _load_tool():
    spec = importlib.util.spec_from_file_location("mca_render_snapshot", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


TOOLMOD = _load_tool()


class SnapshotFixture:
    """A synthetic NTASI_MCA_RENDER_SNAPSHOT built from the compiled layout."""

    def __init__(self) -> None:
        fields = TOOLMOD.parse_struct_fields(TOOLMOD.read_header())
        self.layout, self.size = TOOLMOD.compile_layout(fields)
        self.blob = bytearray(self.size)
        self.set("Version", 1)
        self.set("Size", self.size)
        self.set("Phase", 1)
        self.set("Valid", 1)
        self.set("Channels", 6)
        self.set("SampleRate", 48000)
        self.set("ValidBitsPerSample", 24)
        self.set("FrameCount", self.frames())

    def frames(self) -> int:
        _, _, size, _ = self.layout["Samples"]
        return size // 4 // 6

    def set(self, name: str, value) -> None:
        kind, offset, size, is_array = self.layout[name]
        fmt, width = TOOLMOD.SCALAR[kind]
        if not is_array:
            struct.pack_into(fmt, self.blob, offset, value)
            return
        for index, item in enumerate(value):
            if (index + 1) * width > size:
                raise AssertionError("%s overflows its array" % name)
            struct.pack_into(fmt, self.blob, offset + index * width, item)

    def drive(self, slots, amplitude: int = 4096) -> None:
        """Put a constant-amplitude signal on `slots` and silence elsewhere."""
        frames = self.frames()
        samples = [0] * (frames * 6)
        for frame in range(frames):
            for slot in slots:
                samples[frame * 6 + slot] = amplitude
        self.set("Samples", samples)
        peak = [amplitude if slot in slots else 0 for slot in range(6)]
        self.set("ChannelPeak", peak)
        self.set("ChannelEnergy", [value * frames for value in peak])

    def verify(self, expect: str):
        record = {name: TOOLMOD.unpack(bytes(self.blob), self.layout, name)
                  for name in self.layout}
        return TOOLMOD.verify(record, expect)


class RenderSnapshotDecoderTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.size = SnapshotFixture().size

    def test_left_only_stimulus_verifies_as_left(self) -> None:
        snapshot = SnapshotFixture()
        snapshot.drive((0, 2, 4))
        ok, problems = snapshot.verify("left")
        self.assertTrue(ok, problems)

    def test_left_only_stimulus_is_not_right(self) -> None:
        snapshot = SnapshotFixture()
        snapshot.drive((0, 2, 4))
        ok, problems = snapshot.verify("right")
        self.assertFalse(ok)
        self.assertTrue(any("silent" in p for p in problems), problems)

    def test_a_swapped_channel_pair_is_caught(self) -> None:
        """The failure this whole instrument exists for.

        If the mapping put the left sample on an odd slot, a left-only
        stimulus would come out on the right speakers and nothing downstream
        would notice -- the sound would simply be on the wrong side.
        """
        snapshot = SnapshotFixture()
        snapshot.drive((1, 3, 5))
        ok, problems = snapshot.verify("left")
        self.assertFalse(ok)
        self.assertEqual(len(problems), 6, problems)

    def test_one_dead_slot_is_caught(self) -> None:
        snapshot = SnapshotFixture()
        snapshot.drive((0, 4))  # slot 2, the left tweeter, never written
        ok, problems = snapshot.verify("left")
        self.assertFalse(ok)
        self.assertTrue(any("slot 2" in p for p in problems), problems)

    def test_an_uncaptured_snapshot_is_refused(self) -> None:
        snapshot = SnapshotFixture()
        snapshot.drive((0, 2, 4))
        snapshot.set("Valid", 0)
        ok, problems = snapshot.verify("left")
        self.assertFalse(ok)
        self.assertIn("Valid is 0", problems[0])

    def test_a_connected_pin_path_is_refused(self) -> None:
        """Verification is meant to happen before the speakers can be driven."""
        snapshot = SnapshotFixture()
        snapshot.drive((0, 2, 4))
        snapshot.set("Phase", 2)
        snapshot.set("PortConnected", 1)
        ok, problems = snapshot.verify("left")
        self.assertFalse(ok)
        self.assertTrue(any("Phase is 2" in p for p in problems), problems)
        self.assertTrue(any("PORT_ENABLES_TX_DATA" in p for p in problems),
                        problems)

    def test_unmuted_amplifiers_are_refused(self) -> None:
        snapshot = SnapshotFixture()
        snapshot.drive((0, 2, 4))
        snapshot.set("AmpsOutputActive", 1)
        ok, problems = snapshot.verify("left")
        self.assertFalse(ok)
        self.assertTrue(any("unmuted" in p for p in problems), problems)

    def test_a_refused_period_invalidates_the_reading(self) -> None:
        """A period the supervisor refused is silence the mixer did not make."""
        snapshot = SnapshotFixture()
        snapshot.drive((0, 2, 4))
        snapshot.set("AuthDenied", 1)
        ok, problems = snapshot.verify("left")
        self.assertFalse(ok)
        self.assertTrue(any("AuthDenied" in p for p in problems), problems)

    def test_silence_expectation(self) -> None:
        snapshot = SnapshotFixture()
        snapshot.drive(())
        self.assertTrue(snapshot.verify("silence")[0])
        self.assertFalse(snapshot.verify("any")[0])

        snapshot.drive((0,))
        self.assertFalse(snapshot.verify("silence")[0])
        self.assertTrue(snapshot.verify("any")[0])

    def test_layout_matches_the_published_geometry(self) -> None:
        """The decoder's frame count comes from the header, not from itself."""
        snapshot = SnapshotFixture()
        self.assertEqual(snapshot.frames(), 480)
        self.assertEqual(len(TOOLMOD.SLOT_NAMES), 6)


if __name__ == "__main__":
    unittest.main()
