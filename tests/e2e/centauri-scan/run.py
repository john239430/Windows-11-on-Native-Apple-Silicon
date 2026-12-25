#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Real ARM64 WDK scan TLV -> production ACI/events -> WDK indications replay."""

import argparse, hashlib, json, os, pathlib, shutil, struct, subprocess

ROOT = pathlib.Path(__file__).resolve().parents[3]
HERE = pathlib.Path(__file__).resolve().parent


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=pathlib.Path, required=True)
    a = ap.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    deps = pathlib.Path(os.environ["AURORA_ASAHI_WORKSPACE"]) / "build/deps"
    wdk = deps / "wdk-arm64-26100.6584/package/c"
    sdk = deps / "windows-sdk-cpp-26100.6584/package/c"
    inc = wdk / "Include/10.0.26100.0"
    si = sdk / "Include/10.0.26100.0"
    lib = wdk / "Lib/10.0.26100.0/km/ARM64/wlan/2.0/WificxTLVGenParse.lib"
    cc = os.environ.get("CLANG_CL", "/opt/homebrew/opt/llvm/bin/clang-cl")
    ld = os.environ.get("LINKER", "/opt/homebrew/bin/lld-link")
    shim = out / "shim"
    shim.mkdir()
    (shim / "wdm.h").write_text(
        (inc / "km/wdm.h").read_text().replace("&##_variable", "&_variable")
    )
    includes = [
        shim,
        wdk / "Include/wdf/kmdf/1.33",
        inc / "km/netcx/kmdf/adapter/2.5",
        si / "shared/netcx/shared/1.0",
        inc / "km/crt",
        inc / "km",
        inc / "shared",
        si / "shared",
        si / "ucrt",
        inc / "km/wlan/2.0",
    ]
    flags = [
        cc,
        "--target=aarch64-pc-windows-msvc",
        "/c",
        "/showIncludes",
        "/O1",
        "/Gy",
        "/Zl",
        "/GS-",
        "/Gs9999999",
        "/clang:-mstrict-align",
        "/clang:-fno-builtin",
        "/clang:-Wno-everything",
        "/D_ARM64_",
        "/DARM64",
        "/D_WIN64",
        "/D_KERNEL_MODE",
        "/DNTDDI_VERSION=0x0A000010",
        "/D_WIN32_WINNT=0x0A00",
        "/DKMDF_VERSION_MAJOR=1",
        "/DKMDF_VERSION_MINOR=33",
        "/DNET_VERSION_MAJOR=2",
        "/DNET_VERSION_MINOR=5",
    ] + ["/I" + str(p) for p in includes]
    sources = [
        HERE / "start.S",
        HERE / "radio-runtime.c",
        HERE / "common-runtime.c",
        HERE / "replay.cpp",
        ROOT / "drivers/AppleCentauriWifi/CentauriWifiScanTlv.cpp",
        ROOT / "drivers/AppleCentauriWifi/CentauriWifiWdi.cpp",
        ROOT / "drivers/AppleWifiCommon/WifiCountry.c",
    ]
    bound = (
        set(sources + [pathlib.Path(__file__), HERE / "replay.h"])
        | set((ROOT / "drivers/AppleCentauriWifi").glob("*.[ch]"))
        | set((ROOT / "drivers/AppleCentauriCommon").glob("*.h"))
        | set((ROOT / "drivers/AppleWifiCommon").glob("WifiCountry*.[ch]"))
        | {ROOT / "drivers/AppleCentauriCommon/Centauri.c"}
    )
    report = {
        "result": "incomplete",
        "scope": "offline real WDK ARM64 library and production radio; no RF/Windows/hardware qualification",
        "sources": {str(p.relative_to(ROOT)): sha(p) for p in sorted(bound)},
        "wdk": {
            str(p): sha(p)
            for p in [
                lib,
                lib.parents[2] / "libcntpr.lib",
                lib.parents[2] / "ntoskrnl.lib",
                inc / "km/wdm.h",
                inc / "km/dot11wificxintf.h",
                inc / "km/dot11wificxtypes.hpp",
                inc / "km/wlan/2.0/TlvGenerated_.hpp",
            ]
        },
        "commands": [],
        "tool_hashes": {
            str(pathlib.Path(p).resolve()): sha(pathlib.Path(p).resolve())
            for p in (cc, ld, shutil.which("qemu-system-aarch64"))
        },
    }

    def run(cmd, timeout=90):
        report["commands"].append([str(x) for x in cmd])
        p = subprocess.run(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout, cwd=out
        )
        with (out / "build.log").open("ab") as f:
            f.write(p.stdout)
        if p.returncode:
            raise RuntimeError("command failed; see build.log")
        return p

    try:
        objects = []
        for s in sources:
            obj = out / (s.stem + ".obj")
            extra = (
                ["/std:c++17", "/GR-", "/EHs-c-"]
                if s.suffix == ".cpp"
                else ["/std:c17"]
            )
            compiled = run(flags + extra + ["/Fo" + str(obj), "--", str(s)])
            for line in compiled.stdout.decode(errors="replace").splitlines():
                if line.startswith("Note: including file:"):
                    header = pathlib.Path(
                        line.split("Note: including file:", 1)[1].strip()
                    ).resolve()
                    report["wdk"][str(header)] = sha(header)
            objects.append(obj)
        pe = out / "replay.exe"
        run(
            [
                ld,
                "/subsystem:native",
                "/machine:arm64",
                "/entry:CenScanReplayEntry",
                "/nodefaultlib",
                "/base:0x40200000",
                "/opt:ref",
                "/out:" + str(pe),
                *objects,
                lib,
                lib.parents[2] / "libcntpr.lib",
                lib.parents[2] / "ntoskrnl.lib",
            ]
        )
        b = pe.read_bytes()
        off = struct.unpack_from("<I", b, 60)[0]
        n = struct.unpack_from("<H", b, off + 6)[0]
        olen = struct.unpack_from("<H", b, off + 20)[0]
        opt = off + 24
        base = struct.unpack_from("<Q", b, opt + 24)[0]
        entry = base + struct.unpack_from("<I", b, opt + 16)[0]
        image = bytearray(struct.unpack_from("<I", b, opt + 56)[0])
        if (
            base != 0x40200000
            or len(image) > 0x4000000
            or not base <= entry < base + len(image)
        ):
            raise RuntimeError("unexpected replay image range")
        for i in range(n):
            vs, va, rs, ra = struct.unpack_from("<IIII", b, opt + olen + i * 40 + 8)
            if va + rs > len(image) or ra + rs > len(b):
                raise RuntimeError("replay section outside image")
            image[va : va + rs] = b[ra : ra + rs]
        raw = out / "replay.bin"
        raw.write_bytes(image)
        cmd = [
            shutil.which("qemu-system-aarch64"),
            "-machine",
            "virt",
            "-cpu",
            "cortex-a72",
            "-accel",
            "tcg",
            "-m",
            "256M",
            "-display",
            "none",
            "-nic",
            "none",
            "-monitor",
            "none",
            "-serial",
            "stdio",
            "-semihosting-config",
            "enable=on,target=native",
            "-device",
            f"loader,file={raw},addr={base},force-raw=on",
            "-device",
            f"loader,addr={entry},cpu-num=0",
        ]
        report["commands"].append(cmd)
        p = subprocess.run(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=45
        )
        (out / "console.log").write_bytes(p.stdout)
        lines = p.stdout.decode(errors="replace").splitlines()
        artifacts = []
        for i, line in enumerate(lines):
            if line.startswith("WIRE "):
                _, kind, value = line.split()
                path = out / f"{i:04d}-{kind}.bin"
                path.write_bytes(bytes.fromhex(value))
                artifacts.append({"path": path.name, "sha256": sha(path)})
        failures = [l for l in lines if l.startswith("FAIL ")]
        checks = sum(l.startswith(("PASS ", "FAIL ")) for l in lines)
        report.update(
            result="passed"
            if p.returncode == 0
            and "RESULT PASS" in lines
            and checks >= 40
            and not failures
            else "failed",
            checks=checks,
            failures=failures,
            returncode=p.returncode,
            artifacts=artifacts,
            pe_sha256=sha(pe),
            image_sha256=sha(raw),
        )
        if any(sha(ROOT / path) != value for path, value in report["sources"].items()):
            raise RuntimeError("source changed during replay")
    except subprocess.TimeoutExpired as e:
        (out / "timeout.log").write_bytes(e.stdout or b"")
        report["error"] = "deadline expired"
    except Exception as e:
        report["result"] = "incomplete"
        report["error"] = str(e)
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(
        json.dumps(
            {
                k: report[k]
                for k in ("result", "checks", "failures", "error")
                if k in report
            }
        )
    )
    return 0 if report["result"] == "passed" else 1


if __name__ == "__main__":
    raise SystemExit(main())
