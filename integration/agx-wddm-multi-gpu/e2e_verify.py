#!/usr/bin/env python3
"""Repeatable E2E verification harness for all 21 Apple Silicon GPU profiles.

Compiles and runs the real C implementation across Glass (all 5 firmware
engines: agxw_g14_v27_2, agxw_g15, agxw_g16x, agxw_agx3, agxw_g18 + unified
resources + profiles + params) and Mesa (agx_chip.c, agx_d3dkmt_core.c),
audits clean-room/license hygiene, and verifies all 21 ACPI HWIDs (with
T6032 M3 Ultra excluded) in the built ARM64 AppleAgxWddm.inf.
"""
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]  # .../Glass
UNIF_ROOT = ROOT.parent                      # .../j804/work/unification
MESA_ROOT = UNIF_ROOT / "mesa"

C_SOURCES = [
    ROOT / "integration/agx-wddm-multi-gpu/e2e_verify.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_contract.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_profile.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_kernel_uat.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_graph.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g15_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g14_v27_2_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_uma.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_compute.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_render.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_render.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_sksm.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_bundle.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g15_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g14_v27_2_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_mc.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_translate.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_compute.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_refusal.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_params.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_unified_resources.c",
    ROOT / "drivers/AppleAgxGpu/cores/agx-uat-core/agx_uat.c",
    ROOT / "drivers/AppleDart/AppleDartCore.c",
    ROOT / "drivers/AppleDart/AppleDartHandoffCore.c",
    ROOT / "drivers/AppleDart/AppleDartT8110HandoffMmioCore.c",
    ROOT / "drivers/AppleDisplay/AppleDisplayDirectCore.c",
    MESA_ROOT / "src/asahi/lib/agx_chip.c",
    MESA_ROOT / "src/asahi/lib/agx_d3dkmt_core.c",
    MESA_ROOT / "src/asahi/lib/agx_va_runtime_hole.c",
    MESA_ROOT / "src/util/vma.c",
]

INCLUDES = [
    ROOT / "drivers/AppleAgxWddm/core",
    ROOT / "drivers/AppleAgxGpu/cores/agx-uat-core",
    ROOT / "drivers/AppleAgxGpu/cores/kmd-uapi-core",
    ROOT / "drivers/AppleDart",
    ROOT / "drivers/AppleDisplay",
    MESA_ROOT / "src/asahi/lib",
    MESA_ROOT / "include",
    MESA_ROOT / "include/drm-uapi",
    MESA_ROOT / "src",
]

EXPECTED_INF_HWIDS = [
    "ACPI\\AURA8101",  # J313 M1 G13G
    "ACPI\\AURA8112",  # T8112 M2 G14G
    "ACPI\\AURA6000",  # T6000 M1 Pro G13S
    "ACPI\\AURA6001",  # T6001 M1 Max G13C
    "ACPI\\AURA6002",  # T6002 M1 Ultra G13D
    "ACPI\\AURA6020",  # T6020 M2 Pro G14S
    "ACPI\\AURA6021",  # T6021 M2 Max G14C
    "ACPI\\AURA6022",  # T6022 M2 Ultra G14D
    "ACPI\\AURA8122",  # T8122 M3 G15G
    "ACPI\\AURA6030",  # T6030 M3 Pro G15S
    "ACPI\\AURA6031",  # J516c M3 Max G15C
    "ACPI\\AURA8132",  # T8132 M4 G16G
    "ACPI\\AURA6040",  # T6040 M4 Pro G16S
    "ACPI\\AURA6041",  # T6041 M4 Max G16C
    "ACPI\\AURA8140",  # T8140 A18 Pro G17P
    "ACPI\\AURA8171",  # J813 M5 Air G17G
    "ACPI\\AURA8174",  # J704 M5 MBP G17G
    "ACPI\\AURA6050",  # T6050 M5 Pro G17S
    "ACPI\\AURA6051",  # T6050 M5 Max G17C
    "ACPI\\AURA6052",  # T6050 M5 Ultra G17D
    "ACPI\\AURA8151",  # J804 M6 G18G
]


def check_license_and_clean_room():
    forbidden = [
        "J804_PRIVATE_DATA",
        "tpmtfw-j804",
        "g18wddm.sys",
        "g18win.sys",
        "v25g83.rs",
        "data_segment.rs",
        "SPDX-License-Identifier: GPL-2.0-only",
    ]
    new_files = [
        ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_boot.h",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_boot.c",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_job.h",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_job.c",
        ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_generated_boards.h",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g18_boot.h",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g18_boot.c",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g18_job.h",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g18_job.c",
    ]
    for p in new_files:
        text = p.read_text(errors="ignore")
        if "SPDX-License-Identifier: MIT" not in text:
            raise SystemExit(f"MISSING MIT SPDX in {p}")
        for bad in forbidden:
            if bad in text:
                raise SystemExit(f"CLEAN-ROOM/LICENSE VIOLATION: '{bad}' found in {p}")
    print(f"[hygiene] PASS: verified MIT SPDX & zero GPL-2.0-only/private references across {len(new_files)} new core files")


def check_built_inf_and_sys():
    sys_path = ROOT / "build/apple-agx-wddm/AppleAgxWddm.sys"
    inf_path = ROOT / "build/apple-agx-wddm/AppleAgxWddm.inf"
    if not sys_path.is_file() or sys_path.stat().st_size == 0:
        raise SystemExit(f"MISSING ARTIFACT: {sys_path}")
    if not inf_path.is_file() or inf_path.stat().st_size == 0:
        raise SystemExit(f"MISSING ARTIFACT: {inf_path}")
    inf_text = inf_path.read_text(errors="ignore")
    for hwid in EXPECTED_INF_HWIDS:
        if hwid not in inf_text:
            raise SystemExit(f"MISSING HWID in built INF: {hwid}")
    if "AURA6032" in inf_text:
        raise SystemExit("SCOPE VIOLATION: T6032 (AURA6032) must not be listed in INF")
    print(f"[inf/sys] PASS: verified {len(EXPECTED_INF_HWIDS)}/21 ACPI HWIDs (AURA6032 absent) & {sys_path.stat().st_size} B ARM64 .sys")


def run_c_e2e():
    with tempfile.TemporaryDirectory(prefix="multi_gpu_e2e_") as tmp:
        exe = Path(tmp) / "multi_gpu_e2e"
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
    check_license_and_clean_room()
    run_c_e2e()
    check_built_inf_and_sys()


if __name__ == "__main__":
    main()
