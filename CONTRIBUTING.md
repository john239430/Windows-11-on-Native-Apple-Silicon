# Contributing to Glass

Search [existing issues](https://github.com/aurora-silicon/Glass/issues)
before opening a new bug report or pull request.

## Unified driver model and multi-device compatibility

Glass targets the **`unified-windows`** branch across all supported Apple
Silicon Macs (M1–M6 laptops and desktops). Every contribution must consider
the unified model and preserve compatibility across other devices:

1. **Extend canonical drivers, not per-board forks.** Land changes in the
   shared drivers under `drivers/` instead of adding board-specific copies,
   carrier workarounds, or redundant per-SoC ACPI HIDs (see
   [`docs/driver-unification.md`](docs/driver-unification.md)).
2. **Prefer runtime ADT and ACPI discovery.** Derive MMIO windows, IRQs,
   PMGR domains, GPIOs, and SoC/board identity from the live Apple Device
   Tree (`common/adt/`) or ACPI `_CRS`/`_DSD` properties rather than
   hardcoding single-board addresses or offsets.
3. **Do not break other Apple Silicon devices.** When a genuine silicon,
   firmware, or board-specific quirk is unavoidable, gate it explicitly on
   verified SoC/board/ADT properties, keep shared defaults safe, and never
   silently change behavior for other Macs.
4. **Verify cross-device impact before opening a PR.** Run
   `python3 tests/check-kernel-safety.py` and `tools/driver test all` (plus
   any affected driver/contract tests), and clearly state which Macs/SoCs can
   be affected in the PR's `Risk:` line.

## Code, provenance, and licensing standards

1. **Clean-room and public provenance only.** Acceptable references include
   Asahi/Aurora Linux sources, upstream `aura` / Project Mu / Mesa
   work, public Arm/ACPI/UEFI/HID/WDK documentation, and hardware traces from
   project-owned Macs. Leaked source, private Apple documentation, and
   proprietary firmware or calibration binaries are never acceptable.
2. **No proprietary blobs or build artifacts.** Never commit Apple firmware,
   camera ISP setfiles, ALS calibration blobs, compiled `.hwx` ANE binaries,
   Microsoft WDK/SDK binaries, test-signing certificates/private keys, or
   compiled build outputs (`bin/`, `obj/`, `build/`, `*.sys`, `*.dll`,
   `*.dylib`, `*.so`). Hardware that needs per-machine calibration or vendor
   firmware must load user-extracted files from disk at runtime.
3. **SPDX headers and notices.** Every source file must carry an
   `SPDX-License-Identifier:` header (`MIT` for Glass / Borealis drivers and tools;
   preserve dual-license or `Apache-2.0` headers where applicable). Record any
   imported or adapted upstream code in `LICENSES.md`.
4. **No hardcoded personal paths.** Build scripts and tools must accept
   environment variables (`AURORA_ASAHI_WORKSPACE`, `WDK_ROOT`, `SDK_ROOT`,
   `OUT_DIR`, etc.) or repo-relative paths rather than local `/Users/<you>/...`
   or machine-specific directories.
5. **Hardware behavior over macOS symbol names.** Describe observed hardware
   registers, protocol formats, and specifications in code and comments rather
   than internal macOS class/method names.
6. **Pull request format.** Target `unified-windows`, include `Tested:` and
   `Risk:` lines (stating which Macs/SoCs can be affected) in pull request
   descriptions, confirm compatibility with the unified multi-device model,
   and run relevant host/E2E checks before opening a PR (see
   `.github/workflows/host-tests.yml` and `.github/workflows/pr-text.yml`).

## Reporting bugs and test results

Include:

- Mac model, board (`j813`, `j516c`, `j514s`, `j804`, `j313`, `j714s`, `j713`, `j616c`, etc.), and SoC
  (`T8142`, `T6031`, `T6030`, `T8152`, `T8132`, `T6040`, `T6041`, etc.);
- Windows 11 ARM64 build number;
- exact commit SHAs for `Glass`, `aura`, `mu`, and `mesa`;
- relevant trimmed serial / hypervisor / driver telemetry output; and
- what was tested (`pass`, `fail`, or `not tested`).

## Keep private data private

Review attachments and logs before posting. Never upload serial numbers,
Wi-Fi credentials, Bluetooth MACs/keys, per-machine calibration blobs, raw
Apple Device Trees, copied macOS firmware images, or unredacted memory dumps.
