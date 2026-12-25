#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the real N1 compiler/linker/receipt commands in a retained fixture."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

REPO = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="new retained evidence directory")
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    fixture = out / "source"
    files = [REPO / "tools/driver", REPO / "tests/e2e/centauri-build.py",
             REPO / "tools/internal/driver/verify-windows-arm64-pe.py"]
    files += list((REPO / "tools/internal/driver").glob("*-apple-centauri.py"))
    for component in ("AppleCentauriCommon", "AppleCentauriWifi", "AppleCentauriBluetooth", "AppleCentauriBus", "AppleWifiCommon"):
        files += [p for p in (REPO / "drivers" / component).iterdir() if p.is_file()]
    for source in files:
        target = fixture / source.relative_to(REPO)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
    outcomes = []

    def command(label, arguments, success=True, env=None, message=None):
        invocation = [sys.executable, str(fixture / "tools/driver"), *arguments]
        result = subprocess.run(invocation, cwd=fixture, env=env, text=True, capture_output=True)
        log = out / (label + ".log")
        log.write_text(json.dumps(invocation) + "\n" + result.stdout + result.stderr)
        if (result.returncode == 0) != success:
            raise RuntimeError(f"unexpected exit {result.returncode}: {label}; see {log}")
        if message and message not in result.stdout + result.stderr:
            raise RuntimeError(f"wrong failure for {label}; see {log}")
        outcomes.append({"case": label, "exit_code": result.returncode,
                         "log_sha256": hashlib.sha256(log.read_bytes()).hexdigest()})

    for number in (1, 2):
        directory = out / f"build-{number}"
        command(f"build-{number}", ["build", "centauri-wireless", "--out", str(directory)])
        command(f"verify-{number}", ["verify", "centauri-wireless", "--out", str(directory)])
    first = out / "build-1"
    receipt_file = first / "build-receipt.json"
    receipt_text = receipt_file.read_text()
    receipt = json.loads(receipt_text)
    second = json.loads((out / "build-2/build-receipt.json").read_text())
    if receipt["artifacts"] != second["artifacts"]:
        raise RuntimeError("independent builds produced different driver, INF or platform-library bytes")
    outcomes.append({"case": "reproducible-drivers-infs-and-platform-library", "artifacts": receipt["artifacts"]})
    # ABI 2: the control utility is status|scan|disconnect only. Its verified PE must
    # import nothing that reads a credential or derives a key: no bcrypt.dll and no
    # console or pipe input (the retired passphrase and stdin paths).
    readobj = os.environ.get("LLVM_READOBJ", "/opt/homebrew/opt/llvm/bin/llvm-readobj")
    control = first / "AppleCentauriWifi/CentauriWifiControl.exe"
    table = subprocess.run([readobj, "--coff-imports", str(control)], text=True, capture_output=True, check=True)
    log = out / "control-imports.log"
    log.write_text(table.stdout)
    dlls = sorted(set(re.findall(r"^  Name: (.+)$", table.stdout, re.MULTILINE)))
    symbols = set(re.findall(r"^  Symbol: (\S+)", table.stdout, re.MULTILINE))
    if "DeviceIoControl" not in symbols or "kernel32.dll" not in {name.lower() for name in dlls}:
        raise RuntimeError(f"control utility import table was not read; see {log}")
    retired = {"ReadConsoleA", "ReadConsoleW", "GetConsoleMode", "SetConsoleMode", "SetConsoleCtrlHandler",
               "ReadFile", "PeekNamedPipe", "GetNamedPipeInfo"}
    if ("bcrypt.dll" in {name.lower() for name in dlls} or retired & symbols
            or any(symbol.startswith("BCrypt") for symbol in symbols)):
        raise RuntimeError(f"control utility imports a credential input or key derivation path; see {log}")
    outcomes.append({"case": "control-imports-without-credential-paths", "dlls": dlls,
                     "control_sha256": hashlib.sha256(control.read_bytes()).hexdigest(),
                     "log_sha256": hashlib.sha256(log.read_bytes()).hexdigest()})
    pe_name = "AppleCentauriBus/pe-validation.json"
    pe_file = first / pe_name
    pe_original = pe_file.read_text()
    try:
        for field, value in (("passed", False), ("windows_execution", True),
                             ("sha256", "0" * 64), ("gate_sha256", "0" * 64)):
            changed = json.loads(pe_original)
            changed[field] = value
            pe_file.write_text(json.dumps(changed))
            receipt["artifacts"][pe_name] = hashlib.sha256(pe_file.read_bytes()).hexdigest()
            receipt_file.write_text(json.dumps(receipt))
            command("pe-receipt-" + field + "-refused",
                    ["verify", "centauri-wireless", "--out", str(first)],
                    success=False, message="PE validation receipt mismatch")
        del receipt["artifacts"][pe_name]
        receipt_file.write_text(json.dumps(receipt))
        command("missing-pe-receipt-refused", ["verify", "centauri-wireless", "--out", str(first)],
                success=False, message="receipt must contain")
    finally:
        pe_file.write_text(pe_original)
        receipt_file.write_text(receipt_text)
        receipt = json.loads(receipt_text)
    command("existing-output-refused", ["build", "centauri-wireless", "--out", str(first)],
            success=False, message="File exists")
    artifact = first / "AppleCentauriWifi/AppleCentauriWifi.sys"
    original = artifact.read_bytes()
    try:
        artifact.write_bytes(original + b"tamper")
        command("artifact-tamper-refused", ["verify", "centauri-wireless", "--out", str(first)],
                success=False, message="hash mismatch in artifacts")
    finally:
        artifact.write_bytes(original)
    utility = first / "AppleCentauriWifi/CentauriWifiControl.exe"
    original = utility.read_bytes()
    try:
        utility.write_bytes(original + b"tamper")
        command("control-artifact-tamper-refused", ["verify", "centauri-wireless", "--out", str(first)],
                success=False, message="hash mismatch in artifacts")
    finally:
        utility.write_bytes(original)
    source = fixture / "drivers/AppleCentauriWifi/AppleCentauriWifi.c"
    original = source.read_bytes()
    try:
        source.write_bytes(original + b"\n#error deliberate E2E compiler failure\n")
        command("source-drift-refused", ["verify", "centauri-wireless", "--out", str(first)],
                success=False, message="hash mismatch in sources")
        failed = out / "failed-build"
        command("compile-error-refused", ["build", "centauri-wireless", "--out", str(failed)],
                success=False, message="deliberate E2E compiler failure")
        if (failed / "build-receipt.json").exists():
            raise RuntimeError("failed compilation published a success receipt")
    finally:
        source.write_bytes(original)
    source = fixture / "drivers/AppleCentauriWifi/CentauriWifiControl.c"
    original = source.read_bytes()
    try:
        source.write_bytes(original + b"\n#error deliberate control compiler failure\n")
        failed = out / "failed-control-build"
        command("control-compile-error-refused", ["build", "centauri-wireless", "--out", str(failed)],
                success=False, message="deliberate control compiler failure")
        if (failed / "build-receipt.json").exists():
            raise RuntimeError("failed utility compilation published a success receipt")
    finally:
        source.write_bytes(original)
    try:
        receipt["hardware_qualified"] = True
        receipt_file.write_text(json.dumps(receipt))
        command("hardware-claim-refused", ["verify", "centauri-wireless", "--out", str(first)],
                success=False, message="incorrectly claims hardware_qualified")
    finally:
        receipt_file.write_text(receipt_text)
    env = os.environ.copy()
    env["WDK_ROOT"] = str(out / "missing-wdk")
    command("missing-wdk-refused", ["build", "centauri-wireless", "--out", str(out / "missing-build")],
            success=False, env=env, message="missing dependency")
    command("restored-build-verified", ["verify", "centauri-wireless", "--out", str(first)])
    report = {"result": "passed", "hardware_accessed": False, "hardware_qualified": False,
              "scope": "Real WDK/SDK compile/link and driver/control receipt verification; no Windows execution",
              "cases": outcomes, "source": str(fixture)}
    (out / "e2e-result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"PASS: {len(outcomes)} build/verification checks; evidence: {out / 'e2e-result.json'}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError) as error:
        print(error, file=sys.stderr)
        raise SystemExit(1)
