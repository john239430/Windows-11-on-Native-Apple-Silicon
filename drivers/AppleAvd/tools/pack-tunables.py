#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
pack-tunables.py - Pack locally-extracted AVD direct-mode init + RMW tunable
text tables into the cleanroom AVDT binary format loaded by AppleAvd.sys
(\\SystemRoot\\System32\\drivers\\apple-avd-t8152.bin).

Input text formats (blank lines and '#' comments ignored):
  --init:     <hex_offset_from_avd_base> <hex_value>
  --tunables: <hex_offset_from_avd_base> <hex_mask> <hex_value> [optional_name]

Offsets are translated to strictly disjoint (region, local_offset) pairs:
  region 0 (CTRL):     [0x1100000, 0x1110000) -> 0x485100000 + [0, 0x10000)
  region 1 (WRAPCTRL): [0x10C0000, 0x10C4000) -> 0x4850C0000 + [0, 0x4000)
  region 2 (PIODMA):   [0x1070000, 0x1074000) -> 0x485070000 + [0, 0x4000)
"""

import argparse
import pathlib
import struct
import zlib

AVDT_MAGIC = 0x54445641  # "AVDT"
AVDT_VERSION = 1

REGIONS = (
    (0, 0x1100000, 0x10000, "CTRL"),
    (1, 0x10C0000, 0x4000, "WRAPCTRL"),
    (2, 0x1070000, 0x4000, "PIODMA"),
)


def classify_offset(avd_off: int) -> tuple[int, int]:
    if avd_off & 3:
        raise ValueError(f"Unaligned AVD offset 0x{avd_off:x}")
    for region_id, base, size, _name in REGIONS:
        if base <= avd_off < base + size:
            return region_id, avd_off - base
    raise ValueError(
        f"AVD offset 0x{avd_off:x} falls outside disjoint CTRL/WRAPCTRL/PIODMA apertures"
    )


def parse_u32(tok: str) -> int:
    s = tok.strip()
    invert = False
    if s.startswith("~"):
        invert = True
        s = s[1:].strip()
    while s.endswith(("u", "U", "l", "L")):
        s = s[:-1]
    val = int(s, 0) & 0xFFFFFFFF
    if invert:
        val = (~val) & 0xFFFFFFFF
    return val


def parse_init(path: pathlib.Path) -> list[tuple[int, int, int]]:
    out = []
    for lineno, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) < 2:
            raise ValueError(f"{path}:{lineno}: expected '<offset> <value>'")
        off = parse_u32(parts[0])
        val = parse_u32(parts[1])
        reg, local_off = classify_offset(off)
        out.append((reg, local_off, val))
    return out


def parse_rmw(path: pathlib.Path) -> list[tuple[int, int, int, int]]:
    out = []
    for lineno, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) < 3:
            raise ValueError(f"{path}:{lineno}: expected '<offset> <mask> <value>'")
        off = parse_u32(parts[0])
        mask = parse_u32(parts[1])
        val = parse_u32(parts[2])
        reg, local_off = classify_offset(off)
        out.append((reg, local_off, mask, val))
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description="Pack AVD direct-mode tunables into AVDT binary")
    ap.add_argument("--init", required=True, type=pathlib.Path)
    ap.add_argument("--tunables", required=True, type=pathlib.Path)
    ap.add_argument("--soc", default="0x8152", help="SoC ID (default: 0x8152)")
    ap.add_argument("--out", required=True, type=pathlib.Path)
    args = ap.parse_args()

    soc_id = int(args.soc, 0) & 0xFFFFFFFF
    inits = parse_init(args.init)
    rmws = parse_rmw(args.tunables)

    payload = bytearray()
    for reg, off, val in inits:
        payload += struct.pack("<III", reg, off, val)
    for reg, off, mask, val in rmws:
        payload += struct.pack("<IIII", reg, off, mask, val)

    crc = zlib.crc32(payload) & 0xFFFFFFFF
    hdr = struct.pack("<IIIIII", AVDT_MAGIC, AVDT_VERSION, soc_id, len(inits), len(rmws), crc)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(hdr + payload)
    print(
        f"Wrote {args.out} ({len(hdr) + len(payload)} bytes): "
        f"soc=0x{soc_id:x} init={len(inits)} rmw={len(rmws)} crc32=0x{crc:08x}"
    )


if __name__ == "__main__":
    main()
