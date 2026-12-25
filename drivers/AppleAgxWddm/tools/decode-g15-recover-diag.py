#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode the AgxwG15RecoverDiag registry blob ('G15R', core/agxw_g15_boot.h).

Usage: decode-g15-recover-diag.py <hex string | file with hex>
Accepts plain hex or space/comma separated decimal bytes (PowerShell's
default REG_BINARY rendering).
"""
import struct
import sys

STEPS = {
    0: "ok (recovered in place)",
    1: "core precheck (job/boot not running)",
    2: "first phase handshake (agxw_g15_boot_recover)",
    3: "mailbox/ring error while draining",
    4: "further-halt budget spent",
    5: "a further phase handshake failed",
    6: "drain window (500 ms) expired",
    7: "total recovery budget (1.5 s) expired",
    0x11: "KMD TTBAT retract failed after core recovery",
    0x12: "KMD precheck: core never called",
}
FIELDS = [
    "magic", "version", "size", "attempts", "succeeded", "failed", "fail_step",
    "fail_status", "phase_at_end", "further_halts", "halt_budget", "drain_polls",
    "entry_order_count", "entry_render_inflight", "entry_compute_inflight",
    "drained_bits",
]


def parse(text: str) -> bytes:
    text = text.strip()
    if any(c in text for c in " ,\n") and all(
            t.isdigit() for t in text.replace(",", " ").split()):
        return bytes(int(t) for t in text.replace(",", " ").split())
    return bytes.fromhex("".join(text.split()))


def main() -> int:
    arg = sys.argv[1] if len(sys.argv) > 1 else sys.stdin.read()
    try:
        with open(arg, encoding="utf-8") as f:
            arg = f.read()
    except OSError:
        pass
    b = parse(arg)
    if len(b) < 152:
        print(f"short blob: {len(b)} bytes (want 152)")
        return 1
    v = struct.unpack_from("<16I", b, 0)
    d = dict(zip(FIELDS, v))
    d["fail_status"] = struct.unpack_from("<i", b, 28)[0]
    if d["magic"] != 0x52353147:
        print(f"bad magic {d['magic']:#x}")
        return 1
    for k in FIELDS[3:]:
        val = d[k]
        extra = ""
        if k == "fail_step":
            extra = f"  <- {STEPS.get(val, 'unknown')}"
        if k == "drained_bits":
            names = ["idleTA", "idleFS", "idleCP", "readTA", "readFS", "readCP",
                     "stampTA", "stampFS", "stampCP", "phase!=0"]
            extra = "  [" + " ".join(n for i, n in enumerate(names) if val >> i & 1) + "]"
        print(f"{k:24} {val:#x} ({val}){extra}")
    arrays = ["qread", "qhead", "fw_stamp", "user_stamp", "target_stamp"]
    for i, name in enumerate(arrays):
        ta, fs, cp = struct.unpack_from("<3I", b, 64 + i * 12)
        print(f"{name:24} TA={ta:#x} FS={fs:#x} CP={cp:#x}")
    tail = struct.unpack_from("<7I", b, 124)
    for name, val in zip(["elapsed_us", "boot_recoveries_ok", "boot_recoveries_failed",
                          "error_events", "last_error_word0", "context_fault_reports",
                          "abandoned_stamp_drains"], tail):
        print(f"{name:24} {val:#x} ({val})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
