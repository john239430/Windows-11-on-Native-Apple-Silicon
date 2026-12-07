#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Read-only hardware check of an M4 (T8132) Mac for the Windows port in this fork.

Run on a second computer, with the M4 Mac in aura's (or m1n1's) USB proxy and its left-front USB-C port
cabled to this computer:

    AURADEVICE=/dev/cu.usbmodemXXXX python3 m4_check.py --proxyclient PATH/TO/aura/proxyclient

It reads the Mac's device tree and boot arguments over the proxy and nothing else: no writes, no driver
started, no disk touched. It compares every address the Windows path uses with the MacBook Air 15" (M4,
J715), where that path runs, and writes a plain-text report you can attach to a GitHub issue. The report
names your Mac's model, RAM size, screen size and firmware versions; it contains no serial number or
other identifier.
"""
import argparse
import datetime
import os
import struct
import sys

# The J715's values (Apple's macOS 15.6.1 device tree for Mac16,13, which matches the live J715):
# label: (node, what, value). "what" is reg, irq, compat, children, reg-raw or a property name.
J715 = {
    "mtp": ("/arm-io/mtp", "reg", "0x394600000+0x88000 0x394050000+0x4000"),
    "mtp compatible": ("/arm-io/mtp", "compat", "iop,ascwrap-v6"),
    "dart-mtp": ("/arm-io/dart-mtp", "reg", "0x394800000+0xc000 0x394810000+0x4000"),
    "dart-mtp compatible": ("/arm-io/dart-mtp", "compat", "dart,t8110"),
    "mapper-mtp reg": ("/arm-io/dart-mtp/mapper-mtp", "reg-raw", "0x0"),
    "dockchannel-mtp": ("/arm-io/dockchannel-mtp", "reg", "0x394b00000+0x1000 0x394b14000+0x1000 0x394b30000+0x1000 0x394b34000+0x1000 0x394b28000+0x1000 0x394b2c000+0x1000"),
    "dockchannel-mtp irq": ("/arm-io/dockchannel-mtp", "irq", "1093"),
    "keyboard backlight pwm": ("/arm-io/fpwm1", "reg", "0x3ad044000+0x4000"),
    "fpwm1 children": ("/arm-io/fpwm1", "children", "kbd-backlight"),
    "ans": ("/arm-io/ans", "reg", "0x481600000+0x88000 0x481050000+0x4000 0x200000000+0x0 0x485cc0000+0x60000 0x483000000+0x1000000 0x485b90000+0xc000 0x485d47c00+0x4000 0x485d60000+0x8000"),
    "ans irq": ("/arm-io/ans", "irq", "1004 1003 1006 1005 1018"),
    "sart-ans": ("/arm-io/sart-ans", "reg", "0x485c50000+0xc000 0x485d44000+0x4000 0x485cc0000+0x4000"),
    "usb-drd0": ("/arm-io/usb-drd0", "reg", "0x402280000+0x11800 0x402200000+0x4000 0x40228c000+0x5800 0x402a84000+0x4000 0x402800000+0x4000 0x402a80000+0x4000 0x402080000+0x4000 0x40228d000+0x4000"),
    "usb-drd0 irq": ("/arm-io/usb-drd0", "irq", "1279 1280 1281 1282"),
    "usb-drd1": ("/arm-io/usb-drd1", "reg", "0x40a280000+0x11800 0x40a200000+0x4000 0x40a28c000+0x5800 0x40aa84000+0x4000 0x40a800000+0x4000 0x40aa80000+0x4000 0x40a080000+0x4000 0x40a28d000+0x4000"),
    "usb-drd1 irq": ("/arm-io/usb-drd1", "irq", "1341 1342 1343 1344"),
    "atc-phy0": ("/arm-io/atc-phy0", "reg", "0x402a90000+0x4000 0x402800000+0x4000 0x403000000+0x58000 0x400000000+0x1000000"),
    "atc-phy1": ("/arm-io/atc-phy1", "reg", "0x40aa90000+0x4000 0x40a800000+0x4000 0x40b000000+0x58000 0x408000000+0x1000000"),
    "nub-spmi-a0": ("/arm-io/nub-spmi-a0", "reg", "0x388908000+0x4000 0x388904000+0x4000 0x388900000+0x4000"),
    "hpm0 reg": ("/arm-io/nub-spmi-a0/hpm0", "reg-raw", "0xc 0x3 0x0 0x4 0x0 0x0"),
    "hpm1 reg": ("/arm-io/nub-spmi-a0/hpm1", "reg-raw", "0xa 0x3 0x0 0x4 0x0 0x0"),
    "hpm1 port-location": ("/arm-io/nub-spmi-a0/hpm1", "port-location", "left-rear"),
    "hpm0 port-location": ("/arm-io/nub-spmi-a0/hpm0", "port-location", "left-front"),
    "apcie": ("/arm-io/apcie", "reg", "0x1cb0000000+0x10000000 0x494000000+0x4000 0x497000000+0x40000 0x497040000+0x20000 0x496000000+0x1000000 0x495046200+0x4000 0x495044000+0x4000 0x490028000+0x8000"),
    "apcie compatible": ("/arm-io/apcie", "compat", "apcie,t8132"),
    "apcie msi-vector-offset": ("/arm-io/apcie", "msi-vector-offset", "0x5e2"),
    "wlan compatible": ("/arm-io/apcie/pci-bridge0/wlan", "compat", "wlan-pcie,bcm4387,wlan-pcie,bcm"),
    "dart-apcie0": ("/arm-io/dart-apcie0", "reg", "0x490000000+0x20000"),
    "nub-spmi0": ("/arm-io/nub-spmi0", "reg", "0x388714000+0x4000 0x388704000+0x4000 0x388700000+0x4000"),
    "pmu-main reg": ("/arm-io/nub-spmi0/pmu-main", "reg-raw", "0xe 0x3 0x0 0x4 0x0 0x0"),
    "pmu-main info-clock_offset": ("/arm-io/nub-spmi0/pmu-main", "info-clock_offset", "0x2100,0x6"),
    "smc": ("/arm-io/smc", "reg", "0x38c600000+0x88000 0x38c050000+0x4000 0x38c810000+0x100"),
    "smc compatible": ("/arm-io/smc", "compat", "iop,ascwrap-v6"),
    "sgx irq": ("/arm-io/sgx", "irq", "975 976 977 978 997 999 990 992"),
    "gfx-asc irq": ("/arm-io/gfx-asc", "irq", "994 993 996 995"),
    "disp0": ("/arm-io/disp0", "reg", "0x308000000+0xc20000 0x30a240000+0x10000 0x30a3a8000+0x4000 0x30a800000+0x800000 0x382800000+0xbc000"),
    "dcp": ("/arm-io/dcp", "reg", "0x30ae00000+0x88000 0x30a850000+0x4000 0x30ae2c000+0x3c008"),
    "dcp irq": ("/arm-io/dcp", "irq", "654 653 656 655"),
    "audio-codec-output": ("/arm-io/i2c1/audio-codec-output", "compat", "audio-control,cs42l84"),
    "cpus": ("/cpus", "children", "cpu0,cpu1,cpu2,cpu3,cpu4,cpu5,cpu6,cpu7,cpu8,cpu9"),
    "pmgr": ("/arm-io/pmgr", "reg", "0x380700000+0xcc000 0x388280000+0x80000 0x380000000+0x7c000 0x388200000+0x7c000 0x388004000+0x1000 0x210e20000+0x1268 0x210f00000+0x40088 0x210e40000+0xc010"),
}

# Checks that only apply to Macs with a built-in keyboard and trackpad (the MacBooks).
# The USB-C port names are the MacBooks' too: desktops name their ports differently (back, front).
LAPTOP_ONLY = {"mtp", "mtp compatible", "dart-mtp", "dart-mtp compatible", "mapper-mtp reg", "dockchannel-mtp",
               "dockchannel-mtp irq", "keyboard backlight pwm", "fpwm1 children", "hpm0 port-location",
               "hpm1 port-location"}

BOARDS = {  # T8132 board-id -> (board, Mac, status in this port)
    0x2e: ("J715", "MacBook Air 15\" (M4, 2025)", "runs Windows"),
    0x2c: ("J713", "MacBook Air 13\" (M4, 2025)", "test build"),
    0x22: ("J604", "MacBook Pro 14\" (M4, 2024)", "test build"),
    0x24: ("J623", "iMac 24\" (M4, two ports, 2024)", "in progress"),
    0x26: ("J624", "iMac 24\" (M4, four ports, 2024)", "in progress"),
    0x2a: ("J773g", "Mac mini (M4, 2024)", "in progress"),
}

# The boot stub's iBoot whose GPU firmware (macOS 26.6.2, 25G83) the GPU code runs on the J715.
STUB_IBOOT = "mBoot-18000.161.10"


def text(v):
    if isinstance(v, (bytes, bytearray)):
        return bytes(v).split(b"\0")[0].decode("latin-1")
    return str(v)


def node(adt, path):
    if path == "/":
        return adt
    try:
        return adt[path]
    except Exception:
        return None


def irqs(n):
    v = n._properties.get("interrupts") if n is not None else None
    if isinstance(v, (bytes, bytearray)):
        b = bytes(v)
        return list(struct.unpack(f"<{len(b) // 4}I", b[: len(b) // 4 * 4]))
    if isinstance(v, (list, tuple)):
        return [int(x) for x in v]
    return [] if v is None else [int(v)]


def fmt(v):
    if v is None:
        return "-"
    if isinstance(v, (bytes, bytearray)):
        b = bytes(v)
        t = b.split(b"\0")[0]
        if t and all(32 <= c < 127 for c in t) and len(t) >= len(b) - 1:
            return t.decode()
        if len(b) % 4 == 0 and len(b) <= 64:
            return " ".join(f"{x:#x}" for x in struct.unpack(f"<{len(b) // 4}I", b))
        return b[:32].hex()
    if isinstance(v, (list, tuple)):
        return ",".join(hex(x) if isinstance(x, int) else str(x) for x in v)
    return hex(v) if isinstance(v, int) else str(v)


def value(adt, path, what):
    n = node(adt, path)
    if n is None:
        return "(no node)"
    if what == "reg":
        out = []
        for i in range(8):
            try:
                a, s = n.get_reg(i)
            except Exception:
                break
            out.append(f"{a:#x}+{s:#x}")
        return " ".join(out) or "-"
    if what == "irq":
        return " ".join(str(x) for x in irqs(n)) or "-"
    if what == "compat":
        v = getattr(n, "compatible", None)
        return ",".join(v) if isinstance(v, (list, tuple)) else (str(v) if v else "-")
    if what == "children":
        return ",".join(sorted(c.name for c in n)) or "-"
    if what == "reg-raw":
        return fmt(n._properties.get("reg"))
    return fmt(n._properties.get(what))


def walk(n, path=""):
    for c in n:
        p = f"{path}/{c.name}"
        yield p, c
        yield from walk(c, p)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--proxyclient", default=os.environ.get("AURA_PROXYCLIENT"),
                    help="aura's proxyclient folder (or set AURA_PROXYCLIENT)")
    ap.add_argument("--out", default=None, help="report file (default: m4-check-<board>-<time>.txt)")
    args = ap.parse_args()
    if not args.proxyclient or not os.path.isdir(os.path.join(args.proxyclient, "aura")):
        sys.exit("give --proxyclient: the proxyclient folder of an aura (or m1n1) checkout")
    sys.path.insert(0, os.path.abspath(args.proxyclient))
    from aura.setup import u  # noqa: E402  (connects to AURADEVICE)
    from aura.adt import load_adt  # noqa: E402

    adt = load_adt(u.get_adt())
    ba = u.ba
    chosen = adt["/chosen"]
    chip = int.from_bytes(bytes(chosen._properties.get("chip-id", b"\0\0\0\0"))[:4], "little") \
        if isinstance(chosen._properties.get("chip-id"), (bytes, bytearray)) else chosen.chip_id
    board = int.from_bytes(bytes(chosen._properties.get("board-id", b"\0\0\0\0"))[:4], "little") \
        if isinstance(chosen._properties.get("board-id"), (bytes, bytearray)) else chosen.board_id
    model, target = text(adt._properties.get("model", b"?")), text(adt._properties.get("target-type", b"?"))
    known = BOARDS.get(board) if chip == 0x8132 else None
    stub = text(chosen._properties.get("firmware-version", b"?"))
    sysfw = text(chosen._properties.get("system-firmware-version", b"?"))
    lines = [
        f"m4_check {datetime.datetime.now().isoformat(timespec='seconds')}",
        f"Mac: {model} ({target}), chip {chip:#x}, board {board:#x}"
        + (f" = {known[1]}, {known[2]}" if known else " = not an M4 (T8132) Mac this port knows"),
        f"RAM {ba.mem_size_actual / 2**30:.0f} GB; screen {ba.video.width}x{ba.video.height}",
        f"boot stub firmware {stub}" + ("" if stub == STUB_IBOOT else
            f"  (the GPU code runs on {STUB_IBOOT}, macOS 26.6.2: other stubs give a different GPU firmware)"),
        f"system firmware {sysfw}",
    ]
    laptop = node(adt, "/arm-io/dockchannel-mtp") is not None
    ok = diff = 0
    lines.append("")
    lines.append("Device tree, compared with the MacBook Air 15\" (M4):")
    for label, (path, what, want) in J715.items():
        if label in LAPTOP_ONLY and not laptop:
            lines.append(f"  n/a   {label}: not a MacBook (no built-in keyboard and trackpad)")
            continue
        got = value(adt, path, what)
        if got == want:
            ok += 1
            lines.append(f"  same  {label}")
        else:
            diff += 1
            lines.append(f"  DIFF  {label}\n          this Mac {got}\n          J715     {want}")
    hits = sorted(f"{x}:{p}" for p, n in walk(adt) for x in irqs(n) if 980 <= x <= 989)
    lines.append(f"  {'same' if not hits else 'DIFF'}  no device on interrupt lines 980-989"
                 + ("" if not hits else ": " + " ".join(hits)))
    diff += bool(hits)
    ok += not hits
    wlan = node(adt, "/arm-io/wlan")
    lines.append("")
    lines.append(f"Wi-Fi module: {text(wlan._properties.get('module-instance', b'?')) if wlan is not None else '-'}")
    lines.append(f"Result: {ok} same, {diff} different" + (
        " -- everything the Windows path uses matches the J715" if not diff else
        " -- please attach this report to an issue so the port can be adjusted"))
    report = "\n".join(lines) + "\n"
    print(report)
    out = args.out or f"m4-check-{target.lower()}-{datetime.datetime.now():%Y%m%d-%H%M%S}.txt"
    open(out, "w").write(report)
    print(f"report written to {out}")


if __name__ == "__main__":
    main()
