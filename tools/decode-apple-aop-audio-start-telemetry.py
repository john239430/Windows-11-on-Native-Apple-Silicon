#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode an AppleAopAudio start-telemetry record ("AOST").

WHAT IT READS.  `AppleAopAudioStartTelemetryV3`, a REG_BINARY value the driver
writes under PLUGPLAY_REGKEY_DEVICE -- the `Device Parameters` subkey of the PnP
hardware key:

    HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\NTAS0081\\<instance>\\Device Parameters

On the guest:

    reg query "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\NTAS0081\\0\\Device Parameters" \\
        /v AppleAopAudioStartTelemetryV3

WHY V3 AND NOT V2.  The v2 record had no signature and no sampled bitmap.  Every
field in it was printed as if it had been measured, and seven of them could only
ever read zero because nothing wrote them -- `RtkitCrashed` had no setter at all,
`HardwareReady` was fixed up only on the IOCTL path and so was structurally 0 in
every persisted record, and `LastError == 0` was printed as "(STATUS_SUCCESS)"
whether or not any status had been assigned.  A decoder cannot repair that; the
driver had to carry the evidence.  It now does, and a v2 blob is simply not found
by this decoder rather than being confidently mis-read by it.

WHY IT GENERATES ITS OWN FIELD TABLE.  The v2 decoder carried a hand-written
offset table under a comment claiming the offsets had been "verified against the
compiler".  There was no generation step -- the numbers were transcribed, and the
moment the struct gained a field they were silently wrong.  This script instead
parses the struct out of AppleAopIoctl.h, emits a throwaway C program of
offsetof()/sizeof() calls, compiles it against that same header, and decodes with
the result.  A hand-written offset table cannot help but drift; a generated one
cannot exist without agreeing with the compiler.

The header is Windows kernel source, so the generated program pins the four
Windows scalar types to exact-width stdint types before including it.  Those
widths are fixed by the Windows ARM64 (LLP64) ABI; the struct layout itself is
never transcribed.  `Size` from the record is cross-checked against the compiled
sizeof as a guard.

WHY IT LOCATES THE BASE INSTEAD OF ASSUMING IT.  `Signature` deliberately does
not sit at offset 0.  The decoder scans for it and subtracts its offset, so a
capture with a prefix, or a truncated buffer decoded at an assumed base, is
rejected rather than turned into plausible-looking values.

USAGE.
    decode-apple-aop-audio-start-telemetry.py <file-or-hex>
    reg query ... | decode-apple-aop-audio-start-telemetry.py -

    --raw       source is a raw binary blob rather than hex/reg-query text
    --all       print every field, including those never measured
    --json      machine-readable output
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

HEADER = os.path.join(
    os.path.dirname(os.path.abspath(__file__)),
    "..",
    "drivers",
    "AppleAopAudio",
    "AppleAopIoctl.h",
)

STRUCT = "_NTASI_AOP_TELEMETRY_REPORT"
SIGNATURE = 0x54534F41  # "AOST"

# Windows kernel scalar types, pinned to the widths the ARM64 (LLP64) ABI fixes
# them at.  This is the ONLY thing the generated program asserts about the
# header; field names, order, types and padding all come from the compiler.
WINDOWS_PRELUDE = """\
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
typedef uint32_t ULONG;
typedef uint8_t  UCHAR;
typedef int32_t  LONG;
typedef uint16_t USHORT;
typedef char     CHAR;
typedef uint64_t ULONGLONG;
/* Defined so the header does not reach for <devioctl.h>, which we do not have. */
#define CTL_CODE(DeviceType, Function, Method, Access) 0
"""

# ---------------------------------------------------------------------------
# Decoration.  Every mapping below is transcribed and is DECORATION ONLY: an
# unknown value prints as a bare number rather than being guessed at, so a stale
# table degrades to "less readable" and never to "wrong".
# ---------------------------------------------------------------------------

STAGES = {
    0: ("ENTRY", "PrepareHardware entered; no window mapped yet"),
    1: ("MAP_RESOURCES", "about to map the four _CRS windows"),
    2: ("DART_INSPECT", "about to READ aop_dart (PARAMS/TCR/TTBR)"),
    3: ("PROBE_BOOT", "about to READ the ASC/mailbox/SRAM (writes nothing)"),
    4: ("BRINGUP", "about to WRITE the ASC -- the driver's first write"),
    5: ("REFRESH_VOLATILE", "about to re-read ADMAC/DART after bring-up"),
    6: ("CREATE_CIRCUIT", "about to publish the ACX capture endpoint"),
    7: ("COMPLETE", "PrepareHardware returned STATUS_SUCCESS"),
    8: ("RELEASED", "ReleaseHardware unmapped every window cleanly"),
}

BOOT_MODE = {
    0: "ATTACH (adopted a running core)",
    1: "COLD (started the core)",
    2: "REFUSE (declined to start)",
}

DATAPATH = {
    0: "Unknown -- aop_dart was never inspected",
    1: "Bypass -- DVA == PA, capture may arm",
    2: "BLOCKED: aop_dart is translating; refused",
    3: "BLOCKED: stream neither translating nor bypassing",
    4: "BLOCKED: DART PARAMS did not match T8110/16 KiB",
    5: "BLOCKED: DART window absent",
}

BOOT_POLICY = {0: "AUTO", 1: "COLD_ONLY", 2: "PROBE_ONLY"}

# Which sampled group vouches for which field.  Keyed by MACRO NAME, never by
# bit number, so renumbering the bits in the header cannot silently rebind a
# field to the wrong group.  A field absent from this map is always printed:
# either it is self-describing (DataPathState has an explicit Unknown = 0) or it
# is a header field.
FIELD_GROUP = {
    "CpuControl": "NTASI_AOP_SAMPLED_BOOT_PROBE",
    "I2aControl": "NTASI_AOP_SAMPLED_BOOT_PROBE",
    "A2iControl": "NTASI_AOP_SAMPLED_BOOT_PROBE",
    "BootargsOffset": "NTASI_AOP_SAMPLED_BOOT_PROBE",
    "BootargsSize": "NTASI_AOP_SAMPLED_BOOT_PROBE",
    "SramLength": "NTASI_AOP_SAMPLED_BOOT_PROBE",
    "BootMode": "NTASI_AOP_SAMPLED_BOOT_PLAN",
    "BootReason": "NTASI_AOP_SAMPLED_BOOT_PLAN",
    "CpuRunningBefore": "NTASI_AOP_SAMPLED_BOOT_PLAN",
    "MailboxDirty": "NTASI_AOP_SAMPLED_BOOT_PLAN",
    "BootargsPlausible": "NTASI_AOP_SAMPLED_BOOT_PLAN",
    "BootPolicy": "NTASI_AOP_SAMPLED_BOOT_POLICY",
    "BootargsPatchApplied": "NTASI_AOP_SAMPLED_BOOTARGS_SCAN",
    "BootargsPatched": "NTASI_AOP_SAMPLED_BOOTARGS_WRITE",
    "RtkitHelloMinVersion": "NTASI_AOP_SAMPLED_RTKIT_HELLO",
    "RtkitHelloMaxVersion": "NTASI_AOP_SAMPLED_RTKIT_HELLO",
    "RtkitNegotiatedVersion": "NTASI_AOP_SAMPLED_RTKIT_HELLO",
    "RtkitSystemEndpoints": "NTASI_AOP_SAMPLED_RTKIT_EPMAP",
    "RtkitAppEndpoints": "NTASI_AOP_SAMPLED_RTKIT_EPMAP",
    "RtkitBooted": "NTASI_AOP_SAMPLED_RTKIT_BOOTED",
    "RtkitCrashed": "NTASI_AOP_SAMPLED_RTKIT_CRASH",
    "RtkitLastError": "NTASI_AOP_SAMPLED_RTKIT_ERROR",
    "AudioEndpoint": "NTASI_AOP_SAMPLED_AUDIO_SERVICE",
    "AudioChannel": "NTASI_AOP_SAMPLED_AUDIO_SERVICE",
    "AudioServiceFound": "NTASI_AOP_SAMPLED_AUDIO_SERVICE",
    "AudioAttached": "NTASI_AOP_SAMPLED_AUDIO_ATTACH",
    "AudioConfigured": "NTASI_AOP_SAMPLED_AUDIO_CONFIG",
    "AudioLastRetcode": "NTASI_AOP_SAMPLED_AUDIO_RETCODE",
    "AudioLastRetcodeValid": "NTASI_AOP_SAMPLED_AUDIO_RETCODE",
    "DartParams1": "NTASI_AOP_SAMPLED_DART_PARAMS",
    "DartParams2": "NTASI_AOP_SAMPLED_DART_PARAMS",
    "DartParams3": "NTASI_AOP_SAMPLED_DART_PARAMS",
    "DartParams4": "NTASI_AOP_SAMPLED_DART_PARAMS",
    "DartTcrStreamAop": "NTASI_AOP_SAMPLED_DART_TCR",
    "DartTcrStreamAdmac": "NTASI_AOP_SAMPLED_DART_TCR",
    "DartTtbrStreamAop": "NTASI_AOP_SAMPLED_DART_TTBR",
    "DartTtbrStreamAdmac": "NTASI_AOP_SAMPLED_DART_TTBR",
    "AdmacImprint": "NTASI_AOP_SAMPLED_ADMAC",
    "AdmacTxSramSize": "NTASI_AOP_SAMPLED_ADMAC",
    "AdmacRxSramSize": "NTASI_AOP_SAMPLED_ADMAC",
    "AdmacChannelResidue": "NTASI_AOP_SAMPLED_ADMAC",
    "AdmacChannelDescRing": "NTASI_AOP_SAMPLED_ADMAC",
    "AdmacChannelReportRing": "NTASI_AOP_SAMPLED_ADMAC",
    "AdmacChannelIntStatus": "NTASI_AOP_SAMPLED_ADMAC",
    "PlanRate": "NTASI_AOP_SAMPLED_PLAN",
    "PlanChannels": "NTASI_AOP_SAMPLED_PLAN",
    "PlanPeriodBytes": "NTASI_AOP_SAMPLED_PLAN",
    "PlanPeriods": "NTASI_AOP_SAMPLED_PLAN",
    "PlanRingBytes": "NTASI_AOP_SAMPLED_PLAN",
    "PlanMappedBytes": "NTASI_AOP_SAMPLED_PLAN",
    "PlanRingDeviceAddress": "NTASI_AOP_SAMPLED_PLAN",
    "StreamState": "NTASI_AOP_SAMPLED_STREAM",
    "PacketsCompleted": "NTASI_AOP_SAMPLED_POLL",
    "PollTicks": "NTASI_AOP_SAMPLED_POLL",
    "PollOverruns": "NTASI_AOP_SAMPLED_POLL",
    "LastError": "NTASI_AOP_SAMPLED_LAST_ERROR",
    "CircuitCreated": "NTASI_AOP_SAMPLED_PNP_FLAGS",
    "HardwareReady": "NTASI_AOP_SAMPLED_PNP_FLAGS",
    "CaptureAvailable": "NTASI_AOP_SAMPLED_PNP_FLAGS",
}

# Fields the driver echoes from its own compile-time constants.  ADMAC has no
# register reporting which channel carries the microphone, so these can never be
# read back and no sampled bit may vouch for them.  Labelled, never asserted.
CONFIGURED_NOT_MEASURED = {
    "AdmacChannel": "configured ADMAC channel (constant; not a readback)",
    "AdmacIrqIndex": "configured IRQ output index (constant; not a readback)",
}

FIELD_RE = re.compile(
    r"^\s*(ULONGLONG|ULONG|UCHAR|LONG)\s+([A-Za-z_]\w*)\s*;", re.M
)
SAMPLED_RE = re.compile(
    r"^\s*#define\s+(NTASI_AOP_SAMPLED_\w+)\s*\(1ull\s*<<\s*(\d+)\)", re.M
)


def read_header() -> str:
    try:
        with open(HEADER) as handle:
            return handle.read()
    except OSError as exc:
        raise SystemExit("cannot read %s: %s" % (HEADER, exc))


def parse_struct_fields(header_text: str):
    marker = "typedef struct %s {" % STRUCT
    try:
        start = header_text.index(marker)
        end = header_text.index("\n}", start)
    except ValueError:
        raise SystemExit("could not find %s in the header" % STRUCT)
    body = header_text[start:end]
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    body = re.sub(r"//[^\n]*", "", body)
    fields = [(m.group(1), m.group(2)) for m in FIELD_RE.finditer(body)]
    if not fields:
        raise SystemExit("could not parse any field out of %s" % STRUCT)
    return fields


def parse_sampled_bits(header_text: str):
    """Bit numbers come from the header, never from this file."""
    bits = {m.group(1): int(m.group(2)) for m in SAMPLED_RE.finditer(header_text)}
    if not bits:
        raise SystemExit("could not parse any NTASI_AOP_SAMPLED_* bit")
    return bits


def compile_layout(fields):
    """Ask the compiler where every field is.  No transcribed offsets."""
    compiler = os.environ.get("CC", "cc")
    if shutil.which(compiler) is None:
        raise SystemExit(
            "no C compiler (%s) available; this decoder derives its field "
            "offsets from the header rather than transcribing them, so it "
            "needs one. Set CC." % compiler
        )
    lines = [WINDOWS_PRELUDE, '#include "%s"' % os.path.abspath(HEADER),
             "#define F(n) printf(\"%s|%zu|%zu\\n\", #n, "
             "offsetof(struct " + STRUCT + ", n), "
             "sizeof(((struct " + STRUCT + " *)0)->n));",
             "int main(void) {"]
    for _, name in fields:
        lines.append("  F(%s)" % name)
    lines.append('  printf("__sizeof__|%zu|0\\n", sizeof(struct ' + STRUCT + "));")
    lines.append("  return 0;\n}")
    with tempfile.TemporaryDirectory() as tmp:
        source = os.path.join(tmp, "layout.c")
        binary = os.path.join(tmp, "layout")
        with open(source, "w") as handle:
            handle.write("\n".join(lines) + "\n")
        try:
            subprocess.run([compiler, "-std=c11", "-O0", source, "-o", binary],
                           check=True, stdout=subprocess.DEVNULL)
        except subprocess.CalledProcessError:
            raise SystemExit("could not compile the generated layout program")
        output = subprocess.run([binary], check=True,
                                capture_output=True, text=True).stdout
    layout, total = [], None
    kinds = dict((name, kind) for kind, name in fields)
    for line in output.splitlines():
        name, offset, size = line.split("|")
        if name == "__sizeof__":
            total = int(offset)
            continue
        layout.append((name, kinds[name], int(offset), int(size)))
    return layout, total


def read_blob(argument: str, raw: bool) -> bytes:
    if argument in (None, "-"):
        if raw:
            return sys.stdin.buffer.read()
        text = sys.stdin.read()
    elif raw:
        with open(argument, "rb") as handle:
            return handle.read()
    elif os.path.exists(argument):
        with open(argument, errors="replace") as handle:
            text = handle.read()
    else:
        text = argument
    candidates = re.findall(r"[0-9A-Fa-f]{32,}", text)
    if candidates:
        text = max(candidates, key=len)
    text = re.sub(r"[^0-9A-Fa-f]", "", text)
    if len(text) % 2:
        raise SystemExit("odd number of hex digits (%d)" % len(text))
    return bytes.fromhex(text)


def locate_base(blob: bytes, signature_offset: int) -> int:
    """Find the record by its signature rather than assuming it starts at 0."""
    hits = []
    for candidate in range(0, len(blob) - 3, 4):
        if int.from_bytes(blob[candidate:candidate + 4], "little") == SIGNATURE:
            base = candidate - signature_offset
            if base >= 0:
                hits.append(base)
    if not hits:
        raise SystemExit(
            "no 'AOST' signature (0x%08X) anywhere in %d bytes -- this is not an "
            "AppleAopAudio v3 start-telemetry record. A v2 blob has no signature "
            "and is deliberately not decodable here." % (SIGNATURE, len(blob))
        )
    if len(hits) > 1:
        print("warning: %d signature matches; using the first at base %d"
              % (len(hits), hits[0]), file=sys.stderr)
    return hits[0]


def decode(blob: bytes, base: int, layout):
    values = {}
    for name, kind, offset, size in layout:
        start = base + offset
        if start + size > len(blob):
            continue
        raw = blob[start:start + size]
        value = int.from_bytes(raw, "little")
        if kind == "LONG" and value >= 0x80000000:
            value -= 0x100000000
        values[name] = value
    return values


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("source", nargs="?", help="file, hex string, or '-' for stdin")
    ap.add_argument("--raw", action="store_true", help="source is a raw binary blob")
    ap.add_argument("--all", action="store_true",
                    help="print every field, including those never measured")
    ap.add_argument("--json", action="store_true", help="machine-readable output")
    args = ap.parse_args()

    header_text = read_header()
    fields = parse_struct_fields(header_text)
    sampled_bits = parse_sampled_bits(header_text)
    layout, total = compile_layout(fields)
    offsets = {name: off for name, _, off, _ in layout}
    if "Signature" not in offsets:
        raise SystemExit("the struct has no Signature field; header too old")

    blob = read_blob(args.source, args.raw)
    base = locate_base(blob, offsets["Signature"])
    values = decode(blob, base, layout)

    present = len(blob) - base
    sampled = values.get("Sampled", 0)

    def measured(name: str) -> bool:
        """True when something actually wrote the field this boot."""
        group = FIELD_GROUP.get(name)
        if group is None:
            return True
        bit = sampled_bits.get(group)
        if bit is None:
            return True
        return bool(sampled & (1 << bit))

    def show(name: str, fmt="%d"):
        if name not in values:
            return "NOT PRESENT (record truncated before this field)"
        if not measured(name):
            return "NOT PRESENT (never measured)"
        return fmt % values[name]

    if args.json:
        out = {
            "base": base, "bytes_present": present,
            "sizeof_struct": total,
            "sampled_groups": sorted(
                name for name, bit in sampled_bits.items() if sampled & (1 << bit)),
            "fields": {
                name: (values[name] if measured(name) else None)
                for name in values
            },
            "configured_not_measured": {
                name: values.get(name) for name in CONFIGURED_NOT_MEASURED
            },
        }
        json.dump(out, sys.stdout, indent=2, sort_keys=True)
        sys.stdout.write("\n")
        return 0

    version = values.get("Version")
    size = values.get("Size")
    print("AppleAopAudio start telemetry  v%s" % version)
    print("  record found at base %d; %d bytes present, struct is %d"
          % (base, present, total))
    if size is not None and total is not None and size != total:
        print("  warning: record Size %d != compiled sizeof %d -- the header this "
              "decoder compiled against is not the one the driver was built from"
              % (size, total))
    if present < (size or 0):
        print("  warning: record is TRUNCATED (%d of %d bytes); fields past the "
              "cut print NOT PRESENT" % (present, size))
    print()

    stage = values.get("Stage")
    name, meaning = STAGES.get(stage, ("UNKNOWN", "stage not known to this decoder"))
    print("  STAGE %s  %s" % (stage, name))
    print("        %s" % meaning)
    if stage not in (7, 8):
        print("        ^ flushed BEFORE this operation. If the machine did not")
        print("          reach a prompt, THIS is the operation that killed it.")
    print()

    groups_set = sorted(n for n, b in sampled_bits.items() if sampled & (1 << b))
    print("  measured this boot (%d of %d groups):" % (len(groups_set), len(sampled_bits)))
    if groups_set:
        for chunk in [groups_set[i:i + 3] for i in range(0, len(groups_set), 3)]:
            print("    " + "  ".join(g.replace("NTASI_AOP_SAMPLED_", "") for g in chunk))
    else:
        print("    (none -- no measurement site was reached)")
    print()

    print("  -- the one-shot measurement, taken before anything was written --")
    cpu = values.get("CpuControl")
    if measured("CpuControl") and cpu is not None:
        print("    CPU_CONTROL (ASC+0x44)   0x%08x   CPU_RUN %s"
              % (cpu, "SET" if cpu & (1 << 4) else "CLEAR"))
    else:
        print("    CPU_CONTROL (ASC+0x44)   NOT PRESENT (never measured)")
    print("    CpuRunningBefore         %s" % show("CpuRunningBefore"))
    print("    I2A / A2I control        %s / %s   MailboxDirty %s"
          % (show("I2aControl", "0x%08x"), show("A2iControl", "0x%08x"),
             show("MailboxDirty")))
    print("    bootargs off / size      %s / %s"
          % (show("BootargsOffset", "0x%x"), show("BootargsSize", "0x%x")))
    print("    bootargs plausible       %s   patched %s   keys applied %s"
          % (show("BootargsPlausible"), show("BootargsPatched"),
             show("BootargsPatchApplied")))
    print()

    mode = values.get("BootMode")
    print("  boot mode                  %s"
          % (BOOT_MODE.get(mode, mode) if measured("BootMode")
             else "NOT PRESENT (never measured -- 0 here is NOT 'ATTACH')"))
    print("  boot policy                %s"
          % (BOOT_POLICY.get(values.get("BootPolicy"), values.get("BootPolicy"))
             if measured("BootPolicy") else "NOT PRESENT (never measured)"))
    print("  RTKit booted / crashed     %s / %s"
          % (show("RtkitBooted"),
             show("RtkitCrashed") if measured("RtkitCrashed")
             else "NOT PRESENT (no message ever received -- NOT 'did not crash')"))
    print("  RTKit negotiated version   %s   last error %s"
          % (show("RtkitNegotiatedVersion"), show("RtkitLastError", "0x%08x")))
    print("  audio found / attach / cfg %s / %s / %s"
          % (show("AudioServiceFound"), show("AudioAttached"),
             show("AudioConfigured")))
    print("  data path                  %s"
          % DATAPATH.get(values.get("DataPathState"), values.get("DataPathState")))
    print()

    print("  -- configuration echoes: the driver's own constants, NOT readbacks --")
    for field, note in CONFIGURED_NOT_MEASURED.items():
        print("    %-22s %s   [%s]" % (field, values.get(field), note))
    print()

    print("  hw ready / circuit / capt  %s / %s / %s"
          % (show("HardwareReady"), show("CircuitCreated"),
             show("CaptureAvailable")))
    print("  poll ticks / overruns      %s / %s"
          % (show("PollTicks"), show("PollOverruns")))
    print("  packets completed          %s" % show("PacketsCompleted"))
    if measured("LastError"):
        err = values.get("LastError", 0) & 0xFFFFFFFF
        print("  LastError                  0x%08x%s"
              % (err, "  (STATUS_SUCCESS)" if err == 0 else ""))
    else:
        print("  LastError                  NOT PRESENT (never assigned -- "
              "0 here would NOT mean STATUS_SUCCESS)")

    if args.all:
        print()
        print("  -- every field --")
        for fname, _, off, _ in layout:
            print("    %-26s @%-4d %s" % (fname, off, show(fname)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
