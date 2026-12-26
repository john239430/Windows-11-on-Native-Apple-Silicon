#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AppleAgxWddm J715's firmware-timestamp measurement (G6 of the M4 plan, part 2).

The driver writes it to the render device's driver key at every journal flush while the gate
AgxwJ715GpuTimestamps = 'G6TS' is set: AgxwJ715TsCalib (REG_BINARY), struct agxw_g16_ts_calib in
drivers/AppleAgxWddm/core/agxw_g16_job.h (160 bytes, little-endian). FAILURE-MODES-g16g-25g83.md T2, T5, T7.

    decode-j715-tscalib.py key.txt          a dump with a line "AgxwJ715TsCalib = <hex>"
    decode-j715-tscalib.py record.bin       the raw value
    decode-j715-tscalib.py --hex <hex>
    decode-j715-tscalib.py --selftest

It prints the counts, the rate bounds (recomputed from the raw samples, which must agree with the
driver's), the deviation of the conversion rate (its_hz, 24 MHz) from them, each sample's window, and
the epoch offset between the ITS and the CPU counter (CNTVCT) at the first and the latest sample.
Exit status: 0 the record decodes and its_hz lies within the bounds; 1 it decodes but its_hz lies
outside them (or a count says the timestamps are not sane: backwards or outside nonzero); 2 no record.
"""
import struct
import sys

MAGIC = 0x54363147  # "G16T"
SIZE = 160
SAMPLE = "<QQQQII"
KINDS = {1: "compute", 2: "render"}


def parse(blob):
    if len(blob) < SIZE:
        raise ValueError(f"{len(blob)} bytes, want {SIZE}")
    magic, version, size, updates = struct.unpack_from("<4I", blob, 0)
    if magic != MAGIC or size != SIZE:
        raise ValueError(f"magic {magic:#x} size {size}: not an agxw_g16_ts_calib")
    its_hz, counter_hz = struct.unpack_from("<2Q", blob, 16)
    samples, missing, backwards, outside = struct.unpack_from("<4I", blob, 32)
    first = struct.unpack_from(SAMPLE, blob, 48)
    last = struct.unpack_from(SAMPLE, blob, 88)
    max_its_span, max_cpu_span, hz_low, hz_high = struct.unpack_from("<4Q", blob, 128)
    keys = ("its_start", "its_end", "cpu_post", "cpu_retire", "kind", "generation")
    return {
        "version": version, "updates": updates, "its_hz": its_hz, "counter_hz": counter_hz,
        "samples": samples, "missing": missing, "backwards": backwards, "outside": outside,
        "first": dict(zip(keys, first)), "last": dict(zip(keys, last)),
        "max_its_span": max_its_span, "max_cpu_span": max_cpu_span, "hz_low": hz_low, "hz_high": hz_high,
    }


def bounds(r):
    """The ITS rate bounds from the raw first and latest sample (the driver's rule, exact)."""
    a, z, hz = r["first"], r["last"], r["counter_hz"]
    if r["samples"] < 2 or hz == 0 or z["its_end"] <= a["its_start"] or z["cpu_retire"] <= a["cpu_post"]:
        return 0, 0
    ticks = z["its_end"] - a["its_start"]
    low = ticks * hz // (z["cpu_retire"] - a["cpu_post"])
    high = ticks * hz // (z["cpu_post"] - a["cpu_retire"]) if z["cpu_post"] > a["cpu_retire"] else 2**64 - 1
    return min(low, 2**64 - 1), min(high, 2**64 - 1)


def report(r, out=print):
    ok = True
    out(f"agxw_g16_ts_calib v{r['version']}: {r['samples']} samples, {r['missing']} missing, "
        f"{r['backwards']} backwards, {r['outside']} outside; updates {r['updates']}"
        f"{' (odd: a torn copy)' if r['updates'] & 1 else ''}")
    out(f"  conversion rate (its_hz) {r['its_hz']} Hz; CPU counter {r['counter_hz']} Hz")
    for name in ("first", "last"):
        s = r[name]
        win = (s["cpu_retire"] - s["cpu_post"]) / r["counter_hz"] * 1e6 if r["counter_hz"] else 0
        span = (s["its_end"] - s["its_start"]) / r["its_hz"] * 1e6 if r["its_hz"] else 0
        out(f"  {name:5s} {KINDS.get(s['kind'], s['kind'])} #{s['generation']}: ITS {s['its_start']:#x}..{s['its_end']:#x} "
            f"({span:.1f} us at its_hz), counter window {win:.1f} us")
    low, high = bounds(r)
    if (low, high) != (r["hz_low"], r["hz_high"]):
        out(f"  WARNING: the driver's bounds {r['hz_low']}..{r['hz_high']} differ from the samples' {low}..{high}")
        ok = False
    if low == 0:
        out("  rate: not bounded yet (fewer than two usable samples)")
        ok = False
    else:
        hi = "unbounded" if high == 2**64 - 1 else f"{high}"
        out(f"  rate: {low} .. {hi} Hz")
        if high != 2**64 - 1:
            mid = (low + high) / 2
            out(f"  midpoint {mid:.0f} Hz: its_hz off by {(r['its_hz'] - mid) / mid * 1e6:+.1f} ppm "
                f"(the bounds are +/- {(high - low) / 2 / mid * 1e6:.1f} ppm)")
        inside = low <= r["its_hz"] <= high
        out(f"  its_hz {'inside' if inside else 'OUTSIDE'} the bounds")
        ok = ok and inside
    if r["counter_hz"] and r["its_hz"]:
        for name in ("first", "last"):
            s = r[name]
            its_ns = s["its_start"] * 10**9 // r["its_hz"]
            post_ns = s["cpu_post"] * 10**9 // r["counter_hz"]
            retire_ns = s["cpu_retire"] * 10**9 // r["counter_hz"]
            its_end_ns = s["its_end"] * 10**9 // r["its_hz"]
            same = post_ns <= its_ns <= its_end_ns <= retire_ns
            out(f"  epoch ({name}): ITS start - post {its_ns - post_ns:+d} ns, retirement - ITS end "
                f"{retire_ns - its_end_ns:+d} ns: {'the ITS reads as the CPU counter (one epoch)' if same else 'another epoch'}")
    if r["max_its_span"]:
        out(f"  longest job: {r['max_its_span']} ITS ticks in a {r['max_cpu_span']}-tick counter window")
    if r["backwards"] or r["outside"]:
        ok = False
    return ok


def load(argv):
    if len(argv) >= 2 and argv[0] == "--hex":
        return bytes.fromhex(argv[1])
    data = open(argv[0], "rb").read()
    if data[:4] == struct.pack("<I", MAGIC):
        return data
    for line in data.decode("latin-1").replace("\r", "").split("\n"):
        line = line.strip()
        if line.startswith("AgxwJ715TsCalib") and "=" in line:
            return bytes.fromhex(line.split("=", 1)[1].strip())
    return None


def selftest():
    def rec(samples, first, last, its_hz=24000000, counter_hz=10**9, backwards=0, outside=0):
        b = struct.pack("<4I", MAGIC, 1, SIZE, 2 * samples) + struct.pack("<2Q", its_hz, counter_hz)
        b += struct.pack("<4I", samples, 0, backwards, outside)
        b += struct.pack(SAMPLE, *first) + struct.pack(SAMPLE, *last)
        r = parse(b + struct.pack("<4Q", 0, 0, 0, 0))
        r["hz_low"], r["hz_high"] = bounds(r)
        return r
    # 24 MHz, the CPU counter at 1 GHz, the same epoch: jobs at 1 s and 4 s
    e = 10**9
    f = (24 * 1_000_010, 24 * 1_000_060, e + 0, e + 100_000, 1, 1)
    l = (24 * 4_000_003, 24 * 4_000_040, 4 * e, 4 * e + 50_000, 1, 7)
    r = rec(7, f, l)
    lines = []
    assert report(r, lines.append), lines
    assert r["hz_low"] <= 24000000 <= r["hz_high"], (r["hz_low"], r["hz_high"])
    assert any("one epoch" in x for x in lines), lines
    # 25 MHz: 24 MHz below the bounds
    f2 = (25 * 1_000_010, 25 * 1_000_060, e, e + 100_000, 1, 1)
    l2 = (25 * 4_000_003, 25 * 4_000_040, 4 * e, 4 * e + 50_000, 1, 7)
    r2 = rec(2, f2, l2)
    assert not report(r2, lambda s: None) and r2["hz_low"] > 24000000
    # backwards counted: not sane
    assert not report(rec(7, f, l, backwards=1), lambda s: None)
    # the layout: the 160-byte record round-trips its last field
    blob = struct.pack("<4I", MAGIC, 1, SIZE, 0) + bytes(SIZE - 16 - 16) + struct.pack("<2Q", 5, 6)
    assert parse(blob)["hz_low"] == 5 and parse(blob)["hz_high"] == 6
    print("selftest: PASS")
    return 0


def main(argv):
    if argv[:1] == ["--selftest"]:
        return selftest()
    if not argv:
        print(__doc__)
        return 2
    blob = load(argv)
    if blob is None:
        print("no AgxwJ715TsCalib in the input")
        return 2
    return 0 if report(parse(blob)) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
