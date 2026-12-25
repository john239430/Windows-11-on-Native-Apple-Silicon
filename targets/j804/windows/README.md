# J804 Windows: legacy carrier profile (superseded by unified 4-tier J804)

> **Unification status:** J804 (M6 MacBook Pro, `T8152`) now participates in the unified 4-tier
> stack (`mu` `Tools/mu-build j804` + `J804BoardPkg` + `T8152FamilyPkg`, Aura unified direct
> handoffs, and canonical Glass drivers: `AppleNvme` `NTAS2004`, `AicHal` `T815AIC3`,
> `AppleMtpHid` SCM-over-RTKit `NTAS0050`, `AppleTypeC`/`AppleUsb4` `AURA8158`/`8159`,
> `AppleCentauriBus` `AURA8130`, `AppleAopSensors` broker-first, and `AppleCpuFreqPep`
> `AURA8142`). This legacy carrier directory (`m6input.sys` / `ACPI\NTAS2040`, carrier AHCI
> `AHC0`, carrier `PNP0D10`, and out-of-tree `g18wddm.sys` scripts) is retained solely as a
> backward-compatible fallback until the unified path completes live J804 hardware sign-off
> and `AppleAgxWddm.sys` gains a G18G backend. See [`docs/driver-unification.md`](../../../docs/driver-unification.md).

## Legacy Carrier Model

```
 Windows 11 ARM64 (26100)                     guest, EL1/EL0
   g18wddm (WDDM display + render) / m6input / inbox storahci
   D3D10/11 UMD (Mesa d3d10umd) -> zink -> hk (Vulkan on the GPU)
 ----------------------------------------------------------------
 Project Mu (J804 profile): ACPI tables for the emulated devices
 ----------------------------------------------------------------
 aura carrier (EL2)                           host side of J804
   power and firmware bring-up, vGIC, timer and PMU traps,
   AHCI disk emulation (RAM store or NVMe-backed partition),
   DCP scanout of the guest framebuffer, MTP keyboard/trackpad,
   the emulated input device, the GPU access policy
```

The carrier owns the hardware that Windows cannot drive yet and presents it
through small emulated devices with their own ACPI IDs. Windows sees:

- an AHCI controller whose disk is either uploaded into the carrier's RAM
  store or backed by a GPT partition on the internal NVMe (by name);
- a framebuffer that the carrier scans out to the panel;
- `ACPI\NTAS2040`, the input device (`drivers/m6input/docs/DEVICE.md`);
- the GPU as `ACPI\AGHN0001`, with access mediated by the carrier.

The carrier is chainloaded in place from J804's proxy, after which a
session script on a Mac launches the guest over USB (`tools/`).

## Status (2026-11-21)

In the terms of `drivers/README.md`:

| Component | Level |
|---|---|
| Windows 11 desktop on the RAM route and on the NVMe-backed partition | hardware-tested |
| Internal keyboard and trackpad through the carrier and `m6input.sys` (relative mouse, tap, click, two-finger scroll) | hardware-tested |
| Mac-fed keyboard and pointer (`m6type`) | hardware-tested |
| DWM composing on the GPU (UMD -> zink -> hk): 57-58 flips/s against a 60 Hz vblank over a 36-minute session, no GPU faults | hardware-tested |
| Precision Touchpad collection, Fn layer, haptics | not started |
| USB, Wi-Fi, audio, sleep | not available to the guest |
| Signed (non-test-mode) boot | not available |

The WDDM display/render driver and its render-node core are kept outside
this repository. They are not published here and are not needed to build
or test anything in this profile.

## Build

The pieces come from four repositories; `../pins.json` names the branches.

1. Carrier: aura branch `j804-windows`, built by aura's own scripts.
2. Firmware: Mu branch `j804-windows`, the J804 Windows profile (the FD
   with the input device and the AHCI/scanout flags).
3. User mode: the Mesa J804 Windows branch (hk, zink and the d3d10umd UMD),
   cross-built with `tools/qemu-desktop/build-umd.sh`.
4. This profile:

```sh
targets/j804/windows/build.sh test       # every host check in this profile
OUT_DIR=/path/to/out targets/j804/windows/build.sh m6input
```

`build.sh m6input` builds `m6input.sys` and `m6input.inf` without the WDK
(clang-cl, lld-link, llvm-dlltool) and writes `SHA256SUMS`; two builds give
the same bytes. `publication-builds.json` records the hashes of the current
host build. Test signing (`drivers/m6input/image/`) needs a certificate
that you make yourself and keep outside the repository. No Microsoft files,
Apple firmware, signing keys or Windows images are in this profile.

The guest image is a Windows 11 ARM64 image with test signing on. Drivers
go in offline through WinRE under QEMU (`drivers/m6input/docs/IMAGE.md`,
`tools/gpu-desktop/gpu-desktop-image.py`).

## Running

`tools/README.md` lists every variable. In short: build the carrier and the
FD, record their SHA-256, point the session script at them and at the aura
worktree they came from, run with `--gates-only` first, then for real.
Trackpad firmware is lifted from the machine's own macOS at run time and
named by `M6_TP_FW`; it is never copied into a repository.

## Failure modes

| Symptom | Cause | Where to look |
|---|---|---|
| no guest entry, launcher refused | the FD and the launch flags disagree (the carrier refuses an input FD without `--windows-input`, and the reverse) | `run_guest-*.out` |
| panel black for 7-9 minutes after entry | Windows loading on the emulated disk; not a fault | wait; the serial capture |
| EL2 SError or "Unhandled exception" | carrier fault; the carrier resets J804 itself | no further boot that day (`tools/dayrule.py`) |
| guest SError | a guest access the carrier forwarded | the day rule refuses further GPU desktops that day |
| `ACPI\NTAS2040` unbound | the image has no m6input package | `drivers/m6input/docs/IMAGE.md` |
| keyboard works, trackpad does not | no `M6_TP_FW`, or the MTP trackpad did not come up | the carrier's `MTP up (...)` line |
| desktop draws, then DWM restarts in a loop | the UMD or the GPU path failed on zink | the UMD trace under `C:\g6u\out`; the session's serial lines |
| NVMe verdict not CLEAN | the disk was not closed | do not reset; retry the close |
| J804 Linux not back after the session | this Mac's network side, then the proxy | check the host side before calling J804 down |
