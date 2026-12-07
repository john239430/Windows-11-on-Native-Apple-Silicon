#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the small appended RAM disk that boots tools/uefi-loader's bootmgfw.efi instead of WinPE.

    make_loader_ramdisk.py --loader build/uefi-loader/bootmgfw.efi --out runs/loader-ramdisk

Same container as make_winpe_ramdisk.py (NTASIRDK header + one-FAT32-partition GPT disk, validated with the same port of
Mu's checks), but the volume holds only \\EFI\\Microsoft\\Boot\\bootmgfw.efi (the loader) and \\EFI\\BOOT\\BOOTAA64.EFI.
The loader then publishes the Mac-hosted Windows disk to the firmware and starts the real Windows Boot Manager from it.
Output in --out: loader-ramdisk-<mode>.img + .json (sha256 for the profile's "append" entry).
"""
import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_winpe_ramdisk as base  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--loader", required=True, help="the built EFI application")
    ap.add_argument("--out", required=True)
    ap.add_argument("--size-mb", type=int, default=64, help="FAT32 needs >= ~33 MB")
    ap.add_argument("--mode", choices=("pe", "win"), default="win",
                    help="what the loader boots from the host disk: the WinPE partition or the Windows EFI System Partition")
    ap.add_argument("--name", default=None, help="output file stem (default loader-ramdisk-<mode>)")
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    stage = os.path.join(out, "stage")
    if os.path.exists(stage):
        shutil.rmtree(stage)
    for d in ("efi/microsoft/boot", "efi/boot", "efi/aura"):
        os.makedirs(os.path.join(stage, d))
    shutil.copy2(a.loader, os.path.join(stage, "efi/microsoft/boot/bootmgfw.efi"))
    shutil.copy2(a.loader, os.path.join(stage, "efi/boot/BOOTAA64.EFI"))
    open(os.path.join(stage, "efi/aura/mode.txt"), "w").write(a.mode + "\n")
    stem = a.name or f"loader-ramdisk-{a.mode}"

    disk_base = os.path.join(out, stem + "-disk")
    for ext in (".cdr", ".dmg"):
        if os.path.exists(disk_base + ext):
            os.remove(disk_base + ext)
    subprocess.run(["hdiutil", "create", "-quiet", "-srcfolder", stage, "-volname", "AURALOAD", "-size", f"{a.size_mb}m",
                    "-fs", "MS-DOS FAT32", "-layout", "GPTSPUD", "-format", "UDTO", "-o", disk_base], check=True)
    disk = open(disk_base + ".cdr", "rb").read()
    why, off, psz, info = base.gpt_check(disk)
    if why:
        sys.exit("Mu would reject this disk: " + "; ".join(why))
    crc = zlib.crc32(disk) & 0xffffffff
    hdr = struct.pack("<8sIIQI", base.SIGNATURE, base.VERSION, base.HEADER_SIZE, len(disk), crc)
    hdr += struct.pack("<I", zlib.crc32(hdr) & 0xffffffff)
    img = os.path.join(out, stem + ".img")
    with open(img, "wb") as f:
        f.write(hdr + bytes(base.HEADER_SIZE - len(hdr)))
        f.write(disk)
    sha = hashlib.sha256(open(img, "rb").read()).hexdigest()
    meta = {"mode": a.mode, "loader": os.path.abspath(a.loader), "loader_sha256": hashlib.sha256(open(a.loader, "rb").read()).hexdigest(),
            "disk_size": hex(len(disk)), "partition_offset": hex(off), "partition_size": hex(psz), "fat": info,
            "ramdisk": img, "ramdisk_size": hex(base.HEADER_SIZE + len(disk)), "ramdisk_sha256": sha}
    json.dump(meta, open(os.path.join(out, stem + ".json"), "w"), indent=1)
    shutil.rmtree(stage)
    print(json.dumps(meta, indent=1))


if __name__ == "__main__":
    main()
