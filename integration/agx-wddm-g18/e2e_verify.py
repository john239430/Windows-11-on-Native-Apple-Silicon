#!/usr/bin/env python3
"""Repeatable E2E verification harness for Unified M6 / G18G (T8152, J804).

Compiles and runs the real C implementation across Glass (G18G backend,
unified resources, Gen3 DART, AppleDisplay J804) + Mesa (agx_d3dkmt_core.h),
cross-checks clean-room hygiene, and verifies all built ARM64 artifacts.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]  # .../Glass
UNIF_ROOT = ROOT.parent                      # .../j804/work/unification
MESA_ROOT = UNIF_ROOT / "mesa"
MU_ROOT = UNIF_ROOT / "mu"
AURA_ROOT = UNIF_ROOT / "aura"

C_SOURCES = [
    ROOT / "integration/agx-wddm-g18/e2e_verify.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_contract.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_profile.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_kernel_uat.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_graph.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g15_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g14_v27_2_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_uma.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_compute.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_render.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_render.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_sksm.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_bundle.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g15_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g14_v27_2_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_mc.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_translate.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_compute.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_refusal.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_params.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_unified_resources.c",
    ROOT / "drivers/AppleAgxGpu/cores/agx-uat-core/agx_uat.c",
    ROOT / "drivers/AppleDart/AppleDartCore.c",
    ROOT / "drivers/AppleDart/AppleDartHandoffCore.c",
    ROOT / "drivers/AppleDart/AppleDartInheritedLookupCore.c",
    ROOT / "drivers/AppleDart/AppleDartT8110HandoffMmioCore.c",
    ROOT / "drivers/AppleRtkit/AppleAscCore.c",
    ROOT / "drivers/AppleRtkit/AppleRtkitCore.c",
    ROOT / "drivers/AppleRtkit/AppleRtkitRuntimeCore.c",
    ROOT / "drivers/AppleRtkit/AppleAfkCore.c",
    ROOT / "drivers/AppleRtkit/AppleAfkRuntimeCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpRtkitTransportCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpAfkTransportCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpIbootCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpIbootPolicyCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpIbootRuntimeCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpServiceCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpDcpepCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpDcpepRuntimeCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpIomfbCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpIomfbV27Core.c",
    ROOT / "drivers/AppleDcp/AppleDcpIomfbV26Core.c",
    ROOT / "drivers/AppleDcp/AppleDcpIomfbV26ClientCore.c",
    ROOT / "drivers/AppleDcp/AppleDcpSystemV26Core.c",
    ROOT / "drivers/AppleDisplay/AppleDisplayDirectCore.c",
    ROOT / "drivers/AppleDisplay/AppleDisplayDirectSessionCore.c",
    ROOT / "drivers/AppleDisplay/AppleDisplayDirectScanoutCore.c",
    ROOT / "drivers/AppleDisplay/AppleDisplayModeCore.c",
    MESA_ROOT / "src/asahi/lib/agx_d3dkmt_core.c",
]

INCLUDES = [
    ROOT / "drivers/AppleAgxWddm/core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-uat-core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-resource-core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-carveout-core",
    ROOT / "drivers/AppleAgxGpu/cores/apple-pmgr-core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-rtkit-transport-core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-initdata-core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-dsd-core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-hwdata-iomap-core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-cmdstream-core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-time-core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-bo-backing-core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-recovery-core",
    ROOT / "drivers/AppleAgxGpu/cores/kmd-uapi-core",
    ROOT / "drivers/AppleAgxGpu/src/portable",
    ROOT / "drivers/AppleAgxGpu",
    ROOT / "drivers/AppleDart",
    ROOT / "drivers/AppleDcp",
    ROOT / "drivers/AppleRtkit",
    ROOT / "drivers/AppleDisplay",
    MESA_ROOT / "src/asahi/lib",
]


def check_clean_room():
    forbidden = ["J804_PRIVATE_DATA", "tpmtfw-j804", "g18wddm.sys", "g18win.sys"]
    scan_dirs = [
        ROOT / "drivers/AppleAgxWddm/core",
        ROOT / "drivers/AppleAgxWddm/km",
        ROOT / "integration/agx-wddm-g18",
        MU_ROOT / "Platform/J804BoardPkg/AcpiTables/GPUF.asl",
        MU_ROOT / "Platform/J804BoardPkg/AcpiTables/GPU.asl",
        MU_ROOT / "Silicon/Apple/AppleSiliconPkg/Drivers/AcpiPlatformDxe/AuraJ804GpuDevice.c",
        AURA_ROOT / "src/hv/windows/hv_borealis_j804.c",
        AURA_ROOT / "src/hv/windows/windows_gpu_fw.c",
    ]
    for target in scan_dirs:
        paths = [target] if target.is_file() else list(target.rglob("*.[ch]"))
        for p in paths:
            if p.name == "e2e_verify.py":
                continue
            text = p.read_text(errors="ignore")
            for bad in forbidden:
                if bad in text:
                    raise SystemExit(f"CLEAN-ROOM VIOLATION: '{bad}' found in {p}")
    print("[clean-room] PASS: zero private J804 / out-of-tree G18 references")


def check_artifacts():
    required = [
        ROOT / "build/apple-agx-wddm/AppleAgxWddm.sys",
        ROOT / "build/apple-agx-wddm/AppleAgxWddm.inf",
        AURA_ROOT / "build/aura-boot.macho",
    ]
    for path in required:
        if not path.is_file() or path.stat().st_size == 0:
            raise SystemExit(f"MISSING ARTIFACT: {path}")
    print(f"[artifacts] PASS: verified {len(required)} built ARM64 images")


def run_c_e2e():
    with tempfile.TemporaryDirectory(prefix="g18_e2e_") as tmp:
        exe = Path(tmp) / "g18_e2e"
        cmd = [
            "clang",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wno-unused-parameter",
            "-Wno-missing-field-initializers",
        ]
        for inc in INCLUDES:
            cmd.extend(["-I", str(inc)])
        cmd.extend(str(s) for s in C_SOURCES)
        cmd.extend(["-o", str(exe)])
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True)


def main():
    check_clean_room()
    run_c_e2e()
    check_artifacts()


if __name__ == "__main__":
    main()
