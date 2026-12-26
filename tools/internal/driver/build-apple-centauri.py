#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the N1 kernel consumers without accessing a target or signing keys."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

REPO = Path(__file__).resolve().parents[3]
COMPONENTS = {
    "AppleCentauriWifi": ["AppleCentauriWifi.c", "CentauriWifiRadio.c", "CentauriWifiScanTlv.cpp",
                          "CentauriWifiWdi.cpp", "CentauriWifiCx.cpp"],
    "AppleCentauriBluetooth": ["AppleCentauriBluetooth.c", "CentauriBluetoothHci.c"],
    "AppleCentauriBus": ["AppleCentauriBus.c"],
}


def digest(path: Path) -> str:
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def run(command: list[str], log: Path, cwd: Path = REPO) -> str:
    result = subprocess.run(command, cwd=cwd, text=True, capture_output=True)
    with log.open("a") as stream:
        stream.write(json.dumps({"cwd": str(cwd), "command": command}) + "\n" + result.stdout + result.stderr)
    if result.returncode:
        raise RuntimeError(result.stdout + result.stderr)
    return result.stdout


def inspect(binary: Path, readobj: str, log: Path) -> str:
    headers = run([readobj, "--file-headers", "--coff-imports", str(binary)], log)
    for required in ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_NATIVE",
                     "Name: WDFLDR.SYS", "Name: ntoskrnl.exe"):
        if required not in headers:
            raise RuntimeError(f"{binary.name}: missing {required}")
    if "IMAGE_DLL_CHARACTERISTICS_TERMINAL_SERVER_AWARE" in headers:
        raise RuntimeError(f"{binary.name}: unexpected terminal-server flag")
    return headers


def build(out: Path) -> None:
    workspace = os.environ.get("AURORA_ASAHI_WORKSPACE")
    if not workspace and not (os.environ.get("WDK_ROOT") and os.environ.get("SDK_ROOT")):
        raise RuntimeError("set AURORA_ASAHI_WORKSPACE or both WDK_ROOT and SDK_ROOT")
    deps = Path(workspace or ".") / "build/deps"
    wdk = Path(os.environ.get("WDK_ROOT", str(deps / "wdk-arm64-26100.6584/package/c"))).resolve()
    sdk = Path(os.environ.get("SDK_ROOT", str(deps / "windows-sdk-cpp-26100.6584/package/c"))).resolve()
    compiler = os.environ.get("CLANG_CL", "/opt/homebrew/opt/llvm/bin/clang-cl")
    linker = os.environ.get("LINKER", "/opt/homebrew/bin/lld-link")
    readobj = os.environ.get("LLVM_READOBJ", "/opt/homebrew/opt/llvm/bin/llvm-readobj")
    librarian = os.environ.get("LLVM_LIB", "/opt/homebrew/opt/llvm/bin/llvm-lib")
    inc = wdk / "Include/10.0.26100.0"
    sdkinc = sdk / "Include/10.0.26100.0"
    lib = wdk / "Lib/10.0.26100.0/km/ARM64"
    wdf = wdk / "Lib/wdf/kmdf/ARM64/1.33"
    libraries = [wdf / "wdfdriverentry.lib", wdf / "wdfldr.lib"] + [
        lib / name for name in ("ntoskrnl.lib", "hal.lib", "libcntpr.lib",
                               "ksecdd.lib", "cng.lib", "bufferoverflowfastfailk.lib")]
    netlib = lib / "netcx/kmdf/adapter/2.5/netadaptercxstub.lib"
    scanlib = lib / "wlan/2.0/WificxTLVGenParse.lib"
    wificxlib = lib / "wificx/1.0/wificxstub.lib"
    control_libraries = [sdk / "um/arm64" / name for name in
                         ("kernel32.Lib", "shell32.lib", "BufferOverflowU.lib")]
    for path in [Path(compiler), Path(linker), Path(readobj), Path(librarian), inc / "km/wdm.h",
                 inc / "km/netcx/kmdf/adapter/2.5/netadaptercx.h", inc / "km/wificx/1.0/wificx.h",
                 *libraries, netlib, scanlib, wificxlib, *control_libraries]:
        if not path.is_file():
            raise RuntimeError(f"missing dependency: {path}")
    # Refuse reuse: an old success receipt must never survive a failed build.
    out.mkdir(parents=True, exist_ok=False)
    source_paths = {REPO / "drivers/AppleCentauriCommon/Centauri.c",
                    REPO / "drivers/AppleWifiCommon/WifiCountry.c",
                    REPO / "drivers/AppleWifiCommon/WifiCountry.h",
                    REPO / "drivers/AppleWifiCommon/WifiCountryWin.h",
                    REPO / "common/adt/AppleAdtCore.h",
                    REPO / "tools/driver",
                    Path(__file__).resolve(), Path(__file__).with_name("verify-apple-centauri.py").resolve()}
    platform_sources = [REPO / "drivers/AppleCentauriCommon" / name
                        for name in ("CentauriPlatformCore.c", "CentauriPlatformWdf.c", "CentauriPcieCore.c")]
    source_paths.update(platform_sources)
    control_source = REPO / "drivers/AppleCentauriWifi/CentauriWifiControl.c"
    source_paths.add(control_source)
    control_runtime = control_source.with_name("CentauriControlRuntime.c")
    source_paths.add(control_runtime)
    for component, names in COMPONENTS.items():
        source_paths.update(REPO / "drivers" / component / name for name in names)
        source_paths.add(REPO / "drivers" / component / (component + ".inx"))
    for component in [*COMPONENTS, "AppleCentauriCommon"]:
        source_paths.update((REPO / "drivers" / component).glob("*.h"))
    pe_gate = Path(__file__).with_name("verify-windows-arm64-pe.py").resolve()
    source_paths.add(pe_gate)
    initial_sources = {path: digest(path) for path in source_paths}
    log = out / "build.log"
    shim = out / "wdk-clang-include"
    shim.mkdir()
    # The pinned WDK's token paste is accepted by MSVC but rejected by clang.
    (shim / "wdm.h").write_text((inc / "km/wdm.h").read_text().replace("&##_variable", "&_variable"))
    # clang rejects WDF's C++ opaque enum forward declaration followed by the
    # plain C definition in wdfrequest.h (MSVC accepts it). Give the definition
    # the same fixed underlying type. wdf.h is copied so its quoted include of
    # wdfrequest.h resolves to the shimmed copy; its other includes are made
    # angle includes so they still resolve to the pinned WDK.
    wdf_dir = wdk / "Include/wdf/kmdf/1.33"
    request_text = (wdf_dir / "wdfrequest.h").read_text()
    request_needle = "typedef enum _WDF_REQUEST_TYPE {"
    if request_needle not in request_text:
        raise RuntimeError("wdfrequest.h no longer declares _WDF_REQUEST_TYPE as expected")
    (shim / "wdfrequest.h").write_text(request_text.replace(
        request_needle,
        "typedef enum _WDF_REQUEST_TYPE\n#ifdef __cplusplus\n    : int\n#endif\n{", 1))
    wdf_text = (wdf_dir / "wdf.h").read_text()
    wdf_text = re.sub(r'#include "([^"]+)"', r"#include <\1>", wdf_text)
    if "#include <wdfrequest.h>" not in wdf_text:
        raise RuntimeError("wdf.h no longer includes wdfrequest.h as expected")
    (shim / "wdf.h").write_text(wdf_text)
    includes = [shim, wdk / "Include/wdf/kmdf/1.33",
                inc / "km/netcx/kmdf/adapter/2.5", sdkinc / "shared/netcx/shared/1.0",
                inc / "km/wificx/1.0", inc / "km/wlan/2.0",
                inc / "km/crt", inc / "km", inc / "shared",
                sdkinc / "shared", sdkinc / "ucrt"]
    flags = ["--target=aarch64-pc-windows-msvc", "/nologo", "/c", "/W4", "/WX", "/showIncludes",
             "/kernel", "/GS", "/guard:cf", "/Zl", "/std:c17", "/Brepro",
             "/D_ARM64_", "/DARM64", "/D_WIN64", "/D_KERNEL_MODE", "/DDBG=1",
             "/DKMDF_VERSION_MAJOR=1", "/DKMDF_VERSION_MINOR=33",
             "/DNET_VERSION_MAJOR=2", "/DNET_VERSION_MINOR=5",
             "/DWIFI_VERSION_MAJOR=1", "/DWIFI_VERSION_MINOR=0",
             "/DNTDDI_VERSION=0x0A000010", "/D_WIN32_WINNT=0x0A00"]
    # Header compatibility only: do not disable diagnostics for project code.
    flags += [f"/clang:-Wno-{name}" for name in (
        "unknown-pragmas", "ignored-attributes", "nonportable-include-path",
        "ignored-pragma-intrinsic", "pragma-pack", "microsoft-enum-forward-reference",
        "visibility", "deprecated-declarations", "microsoft-anon-tag", "extra-tokens")]
    flags += [arg for path in includes for arg in ("-imsvc", str(path))]
    artifacts = {}
    headers_used = {inc / "km/wdm.h"}

    def compile_source(source, target, compile_flags=None):
        obj = target / (source.stem + ".obj")
        output = run([compiler, *(flags if compile_flags is None else compile_flags), f"/Fo{obj}", "--", str(source)], log)
        for line in output.splitlines():
            if line.startswith("Note: including file:"):
                headers_used.add(Path(line.split("Note: including file:", 1)[1].strip()).resolve())
        return str(obj)

    platform = out / "AppleCentauriPlatform"
    platform.mkdir()
    platform_objects = [compile_source(source, platform) for source in platform_sources]
    archive = platform / "AppleCentauriPlatform.lib"
    # Archive member names must not contain this build's absolute output path.
    run([librarian, "/nologo", "/machine:arm64", f"/out:{archive}",
         *(Path(obj).name for obj in platform_objects)], log, cwd=platform)
    archive_info = run([readobj, "--file-headers", "--symbols", str(archive)], log)
    if archive_info.count("Machine: IMAGE_FILE_MACHINE_ARM64") != 3:
        raise RuntimeError("platform library must contain three ARM64 objects")
    (platform / "coff.txt").write_text(archive_info)
    artifacts[str(archive.relative_to(out))] = digest(archive)
    for component, names in COMPONENTS.items():
        target = out / component
        target.mkdir()
        sources = [REPO / "drivers" / component / name for name in names]
        if component != "AppleCentauriBus":
            sources.append(REPO / "drivers/AppleCentauriCommon/Centauri.c")
        if component == "AppleCentauriWifi":
            sources.append(REPO / "drivers/AppleWifiCommon/WifiCountry.c")
        objects = []
        for source in sources:
            cpp_flags = ["/std:c++17" if arg == "/std:c17" else arg for arg in flags] + ["/GR-", "/EHs-c-"]
            objects.append(compile_source(source, target, cpp_flags if source.suffix == ".cpp" else None))
            source_paths.add(source)
        binary = target / (component + ".sys")
        linked = libraries + ([netlib, scanlib, wificxlib] if component.endswith("Wifi") else [])
        if component == "AppleCentauriBus":
            linked = [*linked, archive]
        run([linker, "/driver", "/machine:arm64", "/subsystem:native,10.0",
             "/osversion:10.0", "/stack:0x40000", "/guard:cf", "/nodefaultlib",
             "/tsaware:no", "/entry:FxDriverEntry", "/timestamp:0", "/Brepro",
             "/merge:memcmp_=.text", "/merge:memcpy_=.text", "/merge:memmove_=.text",
             "/merge:memset_=.text", "/section:.text,ERP", "/section:.rdata,RP",
             "/section:.data,RWP", "/section:.pdata,RP", f"/out:{binary}",
             *objects, *map(str, linked)], log)
        headers = inspect(binary, readobj, log)
        pe_receipt = target / "pe-validation.json"
        run([sys.executable, str(pe_gate), "--kind", "native", "--receipt", str(pe_receipt), str(binary)], log)
        artifacts[str(pe_receipt.relative_to(out))] = digest(pe_receipt)
        if component.endswith("Wifi") and (
            "Symbol: WdfVersionBindClass" not in headers or
            "NetAdapterCx".encode("utf-16le") not in binary.read_bytes() or
            "WifiCx".encode("utf-16le") not in binary.read_bytes()
        ):
            raise RuntimeError("Wi-Fi binary is missing a required class binding")
        (target / "pe.txt").write_text(headers)
        template = REPO / "drivers" / component / (component + ".inx")
        source_paths.add(template)
        inf = target / (component + ".inf")
        text = template.read_text().replace("$ARCH$", "arm64").replace("$KMDFVERSION$", "1.33")
        if re.search(r"\$[A-Z][A-Z0-9_]*\$", text):
            raise RuntimeError(f"unresolved INF token: {inf}")
        inf.write_text(text)
        for path in (binary, inf):
            artifacts[str(path.relative_to(out))] = digest(path)
    # The administrator utility is a real user-mode executable, not kernel
    # code and not a file silently omitted from the package/receipt.
    control_flags = ["--target=aarch64-pc-windows-msvc", "/nologo", "/c", "/W4", "/WX",
                     "/showIncludes", "/GS", "/guard:cf", "/Zl", "/Oi", "/O2", "/std:c17", "/Brepro",
                     "/D_ARM64_", "/D_WIN64", "/D_WIN32_WINNT=0x0A00"]
    control_flags += [f"/clang:-Wno-{name}" for name in
                      ("unknown-pragmas", "ignored-attributes", "nonportable-include-path", "pragma-pack")]
    control_flags += [arg for path in (sdkinc / "um", sdkinc / "shared", inc / "km/crt")
                      for arg in ("-imsvc", str(path))]
    target = out / "AppleCentauriWifi"
    obj = compile_source(control_source, target, control_flags)
    runtime_obj = compile_source(control_runtime, target, control_flags)
    binary = target / "CentauriWifiControl.exe"
    run([linker, "/machine:arm64", "/subsystem:console,6.2", "/osversion:10.0", "/guard:cf",
         "/nodefaultlib", "/entry:CentauriWifiControlEntry", "/timestamp:0", "/Brepro",
         "/dynamicbase", "/nxcompat", f"/out:{binary}", obj, runtime_obj, *map(str, control_libraries)], log)
    headers = run([readobj, "--file-headers", "--coff-imports", str(binary)], log)
    for required in ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_WINDOWS_CUI", "Name: KERNEL32.dll",
                     "Name: SHELL32.dll"):
        if required not in headers:
            raise RuntimeError(f"control utility: missing {required}")
    (target / "control-pe.txt").write_text(headers)
    pe_receipt = target / "control-pe-validation.json"
    run([sys.executable, str(pe_gate), "--kind", "console", "--receipt", str(pe_receipt), str(binary)], log)
    artifacts[str(pe_receipt.relative_to(out))] = digest(pe_receipt)
    artifacts[str(binary.relative_to(out))] = digest(binary)
    dependency_headers = {}
    for path in sorted(headers_used):
        if path.is_relative_to(REPO) and not path.is_relative_to(out):
            source_paths.add(path)
        else:
            dependency_headers[str(path)] = digest(path)
    if source_paths != initial_sources.keys() or any(digest(p) != sha for p, sha in initial_sources.items()):
        raise RuntimeError("source changed during compilation; no success receipt published")
    receipt = {
        "schema_version": 4, "result": "centauri-drivers-platform-and-control-built",
        "hardware_accessed": False, "platform_provider_implemented": True,
        "hardware_qualified": False, "signed": False,
        "platform_core_implemented": True,
        "limitations": ["Exclusive Mu ACPI handoff required; bus driver unqualified", "No device installation or execution",
                        "No InfVerif or catalog signing", "No Windows WLAN Settings integration"],
        "artifacts": artifacts,
        "sources": {str(p.relative_to(REPO)): digest(p) for p in sorted(source_paths)},
        "tools": {str(Path(p).resolve()): digest(Path(p)) for p in (compiler, linker, readobj, librarian)},
        "libraries": {str(p): digest(p) for p in [*libraries, netlib, scanlib, wificxlib, *control_libraries]},
        "headers": dependency_headers,
    }
    (out / "build-receipt.json").write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n")
    print(f"Built unsigned N1 bus, radio consumers, platform library and Wi-Fi control executable; hardware unqualified: {out}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="new output directory")
    args = parser.parse_args()
    try:
        build(args.out.resolve())
    except (OSError, RuntimeError) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
