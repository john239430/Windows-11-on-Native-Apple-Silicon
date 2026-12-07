#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build an Aurora Mu appended WinPE RAM disk from a mounted Windows ARM64 ISO.

    make_winpe_ramdisk.py --source /path/to/mounted/iso --out runs/winpe

Output, in --out:
  winpe-disk.cdr     raw GPT disk, one FAT32 Basic Data partition holding
                     efi\\, boot\\boot.sdi and sources\\boot.wim (WinPE media layout)
  winpe-ramdisk.img  4 KiB NTASIRDK v2 header + winpe-disk.cdr; the launcher
                     appends this at the Mu image's PcdFdSize
  winpe-ramdisk.json sizes, CRCs and SHA-256s

The disk is produced by `hdiutil create -srcfolder` into a file; no device is
attached or formatted. It is checked against a port of Mu's
NtasiValidateAppendedRamdisk / NtasiValidateGptFatDisk
(Silicon/Apple/AppleSiliconPkg/Include/AppendedRamdisk.h) before wrapping, so a
disk Mu would reject never reaches the Air.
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

SIGNATURE = b"NTASIRDK"
VERSION = 2
HEADER_SIZE = 4096
MAX_IMAGE = 0x40000000
BASIC_DATA = bytes([0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7])


def u16(b, o): return struct.unpack_from("<H", b, o)[0]
def u32(b, o): return struct.unpack_from("<I", b, o)[0]
def u64(b, o): return struct.unpack_from("<Q", b, o)[0]


def fat_ok(bs, size):
    bps, spc, rsv, nfat = u16(bs, 11), bs[13], u16(bs, 14), bs[16]
    total = u16(bs, 19) or u32(bs, 32)
    why = []
    if bs[0] not in (0xE9, 0xEB): why.append("jump")
    if bs[510:512] != b"\x55\xaa": why.append("55aa")
    if not (512 <= bps <= 4096 and bps & (bps - 1) == 0): why.append(f"bps {bps}")
    if not spc or spc & (spc - 1): why.append(f"spc {spc}")
    if not rsv: why.append("reserved")
    if not 1 <= nfat <= 4: why.append(f"fats {nfat}")
    if total * bps != size: why.append(f"total {total}*{bps}={total * bps} != partition {size}")
    return why, {"bytes_per_sector": bps, "sectors_per_cluster": spc, "total_sectors": total,
                 "fat32_label": bs[71:82].decode("ascii", "replace").strip()}


def gpt_check(disk):
    """Mirror of NtasiValidateGptFatDisk; returns (problems, partition offset, size, fat info)."""
    size = len(disk)
    why = []
    if size < 34 * 512 or size % 512 or disk[510:512] != b"\x55\xaa":
        return ["mbr/size"], 0, 0, {}
    if sum(1 for i in range(4) if disk[446 + 16 * i + 4] == 0xEE) != 1:
        why.append("protective MBR")
    h = disk[512:1024]
    if h[:8] != b"EFI PART" or u32(h, 8) != 0x00010000:
        return why + ["GPT signature"], 0, 0, {}
    lbas = size // 512
    hsz, backup, first, last = u32(h, 12), u64(h, 32), u64(h, 40), u64(h, 48)
    elba, ecount, esize = u64(h, 72), u32(h, 80), u32(h, 84)
    hcrc = zlib.crc32(h[:16] + b"\0\0\0\0" + h[20:hsz]) & 0xffffffff
    for cond, msg in ((92 <= hsz <= 512, "header size"), (u32(h, 20) == 0, "reserved"),
                      (u64(h, 24) == 1, "my_lba"), (backup == lbas - 1, f"backup {backup} != {lbas - 1}"),
                      (2 <= first <= last, "usable"), (last < backup, "last usable"),
                      (2 <= elba < first, "entry lba"), (0 < ecount <= 4096, "entry count"),
                      (128 <= esize <= 1024 and esize % 8 == 0, "entry size"),
                      (u32(h, 16) == hcrc, "header crc")):
        if not cond: why.append(msg)
    ents = disk[elba * 512: elba * 512 + ecount * esize]
    if elba * 512 + ecount * esize > first * 512: why.append("entries overlap usable")
    if u32(h, 88) != zlib.crc32(ents) & 0xffffffff: why.append("entries crc")
    parts = []
    for i in range(ecount):
        e = ents[i * esize:(i + 1) * esize]
        if e[:16] == BASIC_DATA:
            f, l = u64(e, 32), u64(e, 40)
            if not (first <= f <= l <= last): why.append(f"partition {i} bounds")
            parts.append((f * 512, (l - f + 1) * 512))
    if len(parts) != 1:
        return why + [f"{len(parts)} Basic Data partitions"], 0, 0, {}
    off, psz = parts[0]
    fwhy, info = fat_ok(disk[off:off + 512], psz)
    return why + fwhy, off, psz, info


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source", required=True, help="mounted Windows ISO root")
    ap.add_argument("--out", required=True)
    ap.add_argument("--stage", help="staging directory (default: <out>/stage)")
    ap.add_argument("--bcd", help="replacement BCD for \\EFI\\Microsoft\\Boot\\BCD "
                                  "(e.g. one with kernel debug enabled)")
    a = ap.parse_args()
    src, out = os.path.abspath(a.source), os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    stage = os.path.abspath(a.stage or os.path.join(out, "stage"))
    if os.path.exists(stage):
        # A run that failed mid-copy leaves the ISO's read-only directory modes.
        for root, dirs, _ in os.walk(stage):
            os.chmod(root, 0o755)
            for d in dirs:
                os.chmod(os.path.join(root, d), 0o755)
        shutil.rmtree(stage)
    os.makedirs(os.path.join(stage, "boot"))
    os.makedirs(os.path.join(stage, "sources"))
    shutil.copytree(os.path.join(src, "efi"), os.path.join(stage, "efi"))
    shutil.copy2(os.path.join(src, "boot", "boot.sdi"), os.path.join(stage, "boot"))
    shutil.copy2(os.path.join(src, "sources", "boot.wim"), os.path.join(stage, "sources"))
    for root, dirs, files in os.walk(stage):  # ISO files are read-only
        for n in dirs + files:
            os.chmod(os.path.join(root, n), 0o755 if n in dirs else 0o644)
    # Mu's PcdForceWindowsBootManager boots exactly \EFI\Microsoft\Boot\bootmgfw.efi from
    # a fixed disk; the ISO only has it at its root. Put it next to the BCD it reads,
    # keeping \EFI\BOOT\BOOTAA64.EFI for the removable-media path.
    shutil.copy2(os.path.join(src, "bootmgfw.efi"),
                 os.path.join(stage, "efi", "microsoft", "boot", "bootmgfw.efi"))
    # Optional replacement boot store (bootmgfw reads \EFI\Microsoft\Boot\BCD).
    if a.bcd:
        for name in ("BCD", "bcd"):
            dstbcd = os.path.join(stage, "efi", "microsoft", "boot", name)
            if os.path.exists(dstbcd):
                shutil.copy2(a.bcd, dstbcd)
                break
        else:
            shutil.copy2(a.bcd, os.path.join(stage, "efi", "microsoft", "boot", "BCD"))

    disk_base = os.path.join(out, "winpe-disk")
    for ext in (".cdr", ".dmg"):
        if os.path.exists(disk_base + ext):
            os.remove(disk_base + ext)
    subprocess.run(["hdiutil", "create", "-quiet", "-srcfolder", stage, "-volname", "WINPE",
                    "-fs", "MS-DOS FAT32", "-layout", "GPTSPUD", "-format", "UDTO",
                    "-o", disk_base], check=True)
    disk_path = disk_base + ".cdr"
    disk = open(disk_path, "rb").read()
    if len(disk) > MAX_IMAGE or len(disk) < 512:
        sys.exit(f"disk is {len(disk):#x} bytes; Mu accepts 512..{MAX_IMAGE:#x}")
    why, off, psz, info = gpt_check(disk)
    if why:
        sys.exit("Mu would reject this disk: " + "; ".join(why))

    crc = zlib.crc32(disk) & 0xffffffff
    hdr = struct.pack("<8sIIQI", SIGNATURE, VERSION, HEADER_SIZE, len(disk), crc)
    hdr += struct.pack("<I", zlib.crc32(hdr) & 0xffffffff)
    assert len(hdr) == 32
    img_path = os.path.join(out, "winpe-ramdisk.img")
    with open(img_path, "wb") as f:
        f.write(hdr + bytes(HEADER_SIZE - len(hdr)))
        f.write(disk)
    sha = hashlib.sha256(open(img_path, "rb").read()).hexdigest()
    meta = {"source": src, "disk": os.path.basename(disk_path), "disk_size": hex(len(disk)),
            "disk_crc32": hex(crc), "partition_offset": hex(off), "partition_size": hex(psz),
            "fat": info, "ramdisk": os.path.basename(img_path),
            "ramdisk_size": hex(HEADER_SIZE + len(disk)), "ramdisk_sha256": sha,
            "files": sorted(os.path.relpath(os.path.join(r, n), stage)
                            for r, _, fs in os.walk(stage) for n in fs)[:400]}
    json.dump(meta, open(os.path.join(out, "winpe-ramdisk.json"), "w"), indent=1)
    shutil.rmtree(stage)
    print(json.dumps({k: v for k, v in meta.items() if k != "files"}, indent=1))


if __name__ == "__main__":
    main()
