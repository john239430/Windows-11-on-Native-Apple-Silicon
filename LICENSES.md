# Licensing and provenance policy

This project combines ideas and, eventually, selected code from multiple
upstreams. A repository-level license is not permission to ignore a more
specific file header.

## Inspected upstreams

| Upstream | Pinned revision | Repository-level license | Important qualification |
| --- | --- | --- | --- |
| Asahi `m1n1` | local `a9d3198e84350eb9857b9b78e8fd7a75e266b4f7` | MIT | Preserve existing file notices and local patch provenance. |
| NT-for-ASi `m1n1_windows` | `b79122508fb45d448eb144153c3ea400b4e3c8b3` | MIT | New files use MIT, BSD-2-Clause-Patent-or-MIT, and MIT-or-BSD-3-Clause forms. Preserve the exact SPDX expression per file. |
| NT-for-ASi Apple Silicon Project Mu | `bfe3e9d24e983b57749a3159acba077ef4f79f07` | BSD-2-Clause at top level | `AppleDartIoMmuDxe`, `AppleEmbeddedGpioControllerDxe`, `AppleSiliconPciPlatformDxe`, and `AppleUsbTypeCBringupDxe` contain conjunctive GPL obligations; Mu/Tiano submodules carry their own licenses. Audit the exact FD composition. |
| Asahi U-Boot | `3b233f59d0b6b57eae5add46a6fa7787ea11388e` | GPL-2.0+ project | Keep U-Boot as a separate firmware artifact; do not copy its implementation into permissive or proprietary components without review. |
| Linux/Asahi drivers | per future source lock | GPL-2.0 family | Hardware behavior is a reference. Reimplement cleanly when the destination license is incompatible. |
| Microsoft Windows ISO/WDK | exact Microsoft distribution terms | Proprietary | Do not redistribute Microsoft binaries through this source tree. Record hashes and obtain media/tools from Microsoft. |
| Asahi `macvdmtool` | `b22ae518be4a8024fa82fd4309ce1510c2025aec` | Apache-2.0 | `auroradbg/native/vdm/apple_hpm_lib.h` is adapted from `AppleHPMLib.h`; `hpm_recover_reboot.cpp` derives the fixed HPM operation from `main.cpp`. Retain `auroradbg/native/vdm/NOTICE` and `LICENSES/Apache-2.0.txt`. |
| Asahi `avd-fw` | open-source MIT AVD CM3 firmware (`avd-fw-v5-t2.bin`, `avd-fw-v4-t0.bin`) | MIT | `drivers/AppleAvd/avd_fw_v5_t2.h` (T8142 / M5) and `drivers/AppleAvd/avd_fw_v4_t0.h` (T6031 / M3 Max) embed the open-source MIT Cortex-M3 queue firmware (Copyright The Asahi Linux Contributors). Retain MIT notice and `LICENSES/MIT.txt`. |
| Asahi Linux DCP (`apple-dcp`) | MIT / dual-licensed protocol headers | MIT | `drivers/AppleDcp/AppleDcpIomfb*Core.{c,h}` and DCP test references retain `Copyright 2021 Alyssa Rosenzweig` and `Copyright The Asahi Linux Contributors` under MIT (`LICENSES/MIT.txt`). |
| Turing Software `virtio-win-mesa` (`triton`) | `7432d34c2bc10c602d72b1ad4058cde98549f98c` (`neptune`) | MIT | `umd/vendor/triton/` vendors the portable Triton D3D10/D3D11 UMD frontend (`Copyright 2026 Turing Software LLC`, MIT). Retain `umd/vendor/triton/PROVENANCE.txt` and `LICENSES/MIT.txt`. |
| Microsoft `ArduinoHidForWindows` | `deb7e5e20d96bab5571ee2629d634375002f5513` | MIT | `drivers/AppleKbdBacklight/AppleKbdBacklightLampArray.c` copies the 292-byte HID LampArray report descriptor from `src/LampArrayReportDescriptor.h` byte for byte (`Copyright (c) Microsoft Corporation`, MIT). The parser and state machine around it are our own. Retain the notice and `LICENSES/MIT.txt`. |
| External GPU port build recipes (`gpu/`) | Mesa (`honeykrisp-port`), DXVK (`dxvk-port`), vkd3d-proton (`vkd3d-port`), Khronos Vulkan-Loader (`vulkan-loader-port`) | MIT / zlib / LGPL-2.1 / Apache-2.0 | `gpu/` contains Aurora's MIT-licensed Windows build harnesses, overlays, and patches applied to external upstream checkouts at build time. Observe each upstream project's license when distributing compiled binaries. |

## External runtime firmware and calibration files

Proprietary Apple firmware, per-machine sensor calibration blobs, and Apple
compiler outputs are never committed to this repository. `aurora-installer`
extracts per-machine/per-model firmware into `ESP:\vendorfw\firmware.tar` +
`ESP:\vendorfw\manifest.txt`, and `tools/stage-aurora-vendorfw.ps1` verifies
every SHA-256 digest and stages files into
`C:\Windows\System32\drivers\aurora-firmware\` at runtime:

- **Apple ISP (`AppleIsp`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\isp_2224_01XX.dat` (J813 IMX958 setfile) and `isp_1921_01XX.dat` (J516c IMX558 setfile), with in-driver clean-room stride handling.
- **Apple AOP Ambient Light (`AppleAopSensors`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\aop-als-cal.bin` (user-extracted per-machine VD6286 `CalibrationData` on J813 and J516c).
- **Apple N1 Wireless (`AppleCentauriBus`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\centauri\j813-ftab.bin` (verified against device-key `FirmwareSha256`; legacy fallback `AppleN1-25G76.ftab`).
- **Apple ANE test harness (`AppleAne/tools/ane-test.c`)**: user-compiled `.hwx` + aux sections supplied via `--fixture-dir <dir>` at runtime.
- **Broadcom wireless (`AppleBcmWifi`, `AppleBcmBluetooth`)**: user-extracted firmware staged under `C:\NTASI\wireless\` (`manifest.json` / `FirmwarePackagePath`).
- **Apple MTP trackpad (`AppleMtpHid`)**: user-extracted `tpmtfw.bin` staged outside source control (`FirmwarePath`).

Per-file `SPDX-License-Identifier` headers and `PROVENANCE.txt`/`NOTICE` files
are authoritative throughout this repository. All Glass Windows drivers
(including Borealis GPU drivers) are licensed under MIT (or dual-licensed with
MIT). This document is an engineering policy, not legal advice.

## Required provenance for every imported or adapted change

Each patch must record:

- upstream repository URL and exact commit;
- original file path and SPDX header;
- whether code was copied, adapted, or cleanly reimplemented from documented
  behavior;
- destination file and license;
- retained copyrights/notices;
- any generated inputs, including ACPI source and platform data;
- reviewer conclusion on license compatibility.

Do not copy GPL Linux or GPL-conjunctive Project Mu driver code into Aura,
Windows drivers, or another differently licensed component. Register layouts,
public bindings, and observed behavior can guide a clean implementation, but
the clean-room boundary must be documented.

The NT-for-ASi vGIC implementation declares a permissive license but says it
was inspired by Linux KVM. Before copying it into a permissive component,
perform a provenance/diff review. If that standard cannot be met,
implement the GICv3 behavior from Arm specifications and target traces without
consulting or line-copying KVM.

## Binary distribution gate

Before distributing an Aura payload, Project Mu FD, U-Boot image, Windows
driver, or combined bundle:

1. generate an inventory of every linked object and embedded data file;
2. map each item to its source commit, license, and notice;
3. satisfy corresponding-source and notice obligations;
4. exclude Microsoft installation files and Apple proprietary firmware unless
   redistribution rights are established;
5. publish artifact hashes separately from third-party binaries when possible.

No current document claims that a combined distributable firmware image has
passed this gate.

## Imports into `targets/j804`

All rows are original J804 work, copied from the project's own private
sources into this repository by file (no history carried), with every file
given an `SPDX-License-Identifier: MIT` line. None of them contains code
from Asahi Linux, m1n1, NT-for-ASi, Project Mu, the WDK or another Apple
Silicon Windows project, and none contains Apple code, firmware or data
copied from Apple files; values that only the user's own macOS holds (the
trackpad firmware container) are named at run time and never committed.

| Destination | Source and revision | Original header | Method | License | Notices | Review |
| --- | --- | --- | --- | --- | --- | --- |
| `targets/j804/windows/drivers/m6input/` | project-private `m6input` repository (no public remote), `main` `32d2d44` | none (MIT intent stated in its README) | copied and adapted: host paths and device names made configurable, internal references replaced by `docs/DEVICE.md`/`docs/PROTOCOL.md`, a socket publish race in `m6type serve` fixed; `m6input.sys` builds byte-identical to the source revision | MIT | none | written from the HID 1.11 specification, the HID Usage Tables, the UEFI/ACPI specifications and Microsoft's public driver documentation; `driver/include/m6_km.h` and `m6_hid.h` are hand-written declarations of documented WDM/HID interfaces with no WDK text |
| `targets/j804/windows/tools/` (session scripts, `dayrule.py`, `gpu-desktop/`, `qemu-desktop/`, `qemu-display/`) | project-private Windows-on-J804 tool directory (unversioned), snapshot 2026-11-21 | none | copied and adapted: every host path, artifact hash and machine value moved to environment variables; internal references removed | MIT | none | own code; guest `.cmd` scripts use only inbox Windows tools; the ETW provider GUID in `qemu-desktop/guest/g6dprep.cmd` is Microsoft's public DxgKrnl provider ID |
| `targets/j804/windows/tools/lib/m6winlib.py` | the same tool directory's QEMU/WinRE harness | none | extracted (the helpers the carried tools use) and reorganized | MIT | none | own code |
| `targets/j804/windows/tools/fbdump.py`, `serial-reader.py`, `scandump.py` | the project's private helper scripts | none | rewritten / copied with the proxyclient path as an argument | MIT | none | own code; reads aura's proxy interface only |
| `targets/j804/windows/tools/qemu-display/` | the same tool directory | none | copied | MIT | none | own code from the UEFI specification (GOP, ACPI table protocol, simple file system); QEMU-only |
