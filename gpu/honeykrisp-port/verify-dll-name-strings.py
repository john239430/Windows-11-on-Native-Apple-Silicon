#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
List the DLL names a built PE image can open by name at run time.

WHY THIS EXISTS. build-windows.sh checks the import table against a reviewed
allowlist, but a library opened with LoadLibrary/GetModuleHandle never appears
there. Mesa's Win32 WSI, for one, carries LoadLibraryA("DXGI.DLL") and
LoadLibraryA("DComp.DLL") behind a software-WSI check that Honeykrisp keeps
true. A later Mesa change that flips that, or adds another LoadLibrary, would
pass the import check silently. This scan makes it visible.

Every "*.dll" string in the image is found, case-insensitively, in ASCII and
in UTF-16LE. The occurrences that ARE the import directory's (and delay-import
directory's) DLL names, and the export directory's own name, are structural
and listed separately. Every other occurrence must be in APPROVED below, which
records where each string comes from; anything else fails the check. An
approved entry that is absent is reported, not failed.

usage: verify-dll-name-strings.py IMAGE [--json OUT]
"""

import json
import re
import struct
import sys

# (encoding, exact string): source, at Mesa ab5e5ac02dc7 (j813-g17-windows)
# and llvm-mingw 20260616.
APPROVED = {
    ("ascii", "AuroraD3D11Triton.dll"):
        "src/asahi/lib/agx_d3dkmt_bridge.c agx_d3dkmt_bridge_install(): "
        "GetModuleHandleExA(0) retains an already-loaded runtime provider; "
        "GetProcAddress acquires exact ABI4 callbacks, no LoadLibrary or "
        "search-path load; FreeLibrary balances successful teardown/failure",

    ("ascii", "DXGI.DLL"):
        "src/vulkan/wsi/wsi_common_win32.cpp:1042 LoadLibraryA in "
        "dxgi_get_factory(), called only from wsi_win32_init_wsi() when the "
        "WSI device is not software (:1112); src/asahi/vulkan/hk_wsi.c:107 "
        "sets sw_device = true on Windows, so Honeykrisp never loads it",
    ("ascii", "DComp.DLL"):
        "src/vulkan/wsi/wsi_common_win32.cpp:1071 LoadLibraryA in "
        "dcomp_get_device(), same guard (:1112, hk_wsi.c:107): never loaded",
    ("utf16", "gdi32.dll"):
        "src/asahi/lib/agx_d3dkmt.c:31-33 GetModuleHandleW, then "
        "LoadLibraryW, for the D3DKMT entry points; GDI32.dll is also "
        "imported and on the allowlist",
    ("utf16", "kernel32.dll"):
        "libc++ src/chrono.cpp (llvm-mingw libc++.a member "
        "chrono.cpp.obj): GetModuleHandleW + GetProcAddress for "
        "GetSystemTimePreciseAsFileTime; no LoadLibrary, and KERNEL32.dll "
        "is imported",
    ("ascii", "d3d11.dll"):
        "src/vulkan/wsi/wsi_common_win32.cpp:564 LoadLibraryA in unified-windows "
        "Win32 WSI D3D11 adapter LUID path (PR #2108)",
    ("ascii", "dxgi.dll"):
        "src/vulkan/wsi/wsi_common_win32.cpp LoadLibraryA in unified-windows "
        "Win32 WSI DXGI adapter LUID path (PR #2108)",
    ("utf16", "advapi32.dll"):
        "llvm-mingw 20261202 libc++/runtime SystemFunction036/registry lookup",
}

NAME = rb"[A-Za-z0-9_.%:\\/\-]"
ASCII_RE = re.compile(rb"(?i)" + NAME + rb"*\.dll(?![A-Za-z0-9_])")
UTF16_RE = re.compile(rb"(?i)(?:" + NAME + rb"\x00)*\.\x00d\x00l\x00l\x00"
                      rb"(?![A-Za-z0-9_]\x00)")


def fail(msg):
    sys.exit(f"verify-dll-name-strings: {msg}")


def parse(data):
    if data[:2] != b"MZ":
        fail("not a PE image")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        fail("no PE signature")
    nsect, = struct.unpack_from("<H", data, pe + 6)
    opt_size, = struct.unpack_from("<H", data, pe + 20)
    opt = pe + 24
    magic, = struct.unpack_from("<H", data, opt)
    dd = opt + (112 if magic == 0x20B else 96)
    ndirs, = struct.unpack_from("<I", data, dd - 4)
    dirs = [struct.unpack_from("<II", data, dd + 8 * i) for i in range(ndirs)]
    sections = []
    for i in range(nsect):
        off = opt + opt_size + 40 * i
        name = data[off:off + 8].rstrip(b"\0").decode("ascii", "replace")
        vsize, va, rsize, raw = struct.unpack_from("<IIII", data, off + 8)
        sections.append((name, va, max(vsize, rsize), raw, rsize))
    return dirs, sections


def main(argv):
    if len(argv) not in (2, 4) or (len(argv) == 4 and argv[2] != "--json"):
        sys.exit(__doc__)
    data = open(argv[1], "rb").read()
    dirs, sections = parse(data)

    def rva_to_off(rva):
        for _, va, size, raw, rsize in sections:
            if va <= rva < va + size and rva - va < rsize:
                return raw + rva - va
        fail(f"RVA 0x{rva:x} is outside every section")

    def section_of(off):
        for name, _, _, raw, rsize in sections:
            if raw <= off < raw + rsize:
                return name
        return "(headers)"

    def cstr(off):
        return data[off:data.index(b"\0", off)].decode("ascii")

    structural = {}
    imp_rva = dirs[1][0] if len(dirs) > 1 else 0
    while imp_rva:
        desc = rva_to_off(imp_rva)
        name_rva = struct.unpack_from("<I", data, desc + 12)[0]
        if not any(data[desc:desc + 20]):
            break
        off = rva_to_off(name_rva)
        structural[off] = ("import", cstr(off))
        imp_rva += 20
    delay_rva = dirs[13][0] if len(dirs) > 13 else 0
    while delay_rva:
        desc = rva_to_off(delay_rva)
        if not any(data[desc:desc + 32]):
            break
        off = rva_to_off(struct.unpack_from("<I", data, desc + 4)[0])
        structural[off] = ("delay-import", cstr(off))
        delay_rva += 32
    if dirs[0][0]:
        off = rva_to_off(struct.unpack_from("<I", data,
                                            rva_to_off(dirs[0][0]) + 12)[0])
        structural[off] = ("export-name", cstr(off))

    hits = [("ascii", m.start(), m.group().decode("ascii"))
            for m in ASCII_RE.finditer(data)]
    hits += [("utf16", m.start(), m.group().decode("utf-16le"))
             for m in UTF16_RE.finditer(data)]

    result = {"image": argv[1], "structural": [], "runtime": [],
              "unapproved": [], "approved_absent": []}
    seen = set()
    for enc, off, s in sorted(hits, key=lambda h: h[1]):
        where = f"{section_of(off)}+file 0x{off:x}"
        if enc == "ascii" and off in structural:
            kind, name = structural[off]
            if name != s:
                fail(f"{kind} name {name!r} scanned as {s!r}")
            result["structural"].append({"kind": kind, "name": s,
                                         "where": where})
            continue
        entry = {"encoding": enc, "name": s, "where": where}
        seen.add((enc, s))
        if (enc, s) in APPROVED:
            entry["source"] = APPROVED[(enc, s)]
            result["runtime"].append(entry)
        else:
            result["unapproved"].append(entry)
    result["approved_absent"] = [f"{e}:{s}" for e, s in APPROVED
                                 if (e, s) not in seen]
    found_structural = {(k, n) for k, n in structural.values()}
    if len(result["structural"]) != len(found_structural):
        fail("not every import/export name string was found by the scan")

    print(f"{argv[1]}")
    print("  structural (import/export directory names):")
    for e in result["structural"]:
        print(f"    {e['kind']:12} {e['name']}")
    print("  opened by name at run time (approved):")
    for e in result["runtime"]:
        print(f"    {e['encoding']:5} {e['name']:16} {e['where']}")
        print(f"          {e['source']}")
    for a in result["approved_absent"]:
        print(f"  approved, not present: {a}")
    for e in result["unapproved"]:
        print(f"  UNAPPROVED {e['encoding']} {e['name']} at {e['where']}")
    if len(argv) == 4:
        with open(argv[3], "w", encoding="utf-8") as f:
            json.dump(result, f, indent=1)
            f.write("\n")
    if result["unapproved"]:
        print("  result: FAIL (a *.dll string outside the import table is not "
              "approved; record its source in APPROVED or remove it)")
        return 1
    print("  result: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
