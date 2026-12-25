# J514s target

J514s is the 14-inch MacBook Pro with the M3 Pro (Mac15,6, T6030). Windows
runs as the guest of Aura with Mu as its firmware, booted over USB-C DFU.

## Status

✅ works on hardware · 🟡 partial · ❌ not yet (the same legend as the
[top-level README](../../README.md#hardware-support)).

| Subsystem | State |
|---|---|
| Boot and internal NVMe | ✅ `AppleNvme` (SART3); Windows boots from the internal disk |
| CPU and interrupts | ✅ `AicHal` with AIC3 and the T6030 MSI bank |
| CPU frequency | ✅ `AppleCpuFreqPep`, with the P-state ladder from the ADT |
| Display | ✅ internal display |
| GPU acceleration | ✅ `AppleAgxWddm` (G15S; D3D11, D3D12, Vulkan/Borealis, OpenGL via Zink) |
| Keyboard and trackpad | ✅ `AppleMtpHid` |
| Audio | ✅ `AppleMcaAudio` (speakers and microphone) |
| USB-C | ✅ `AppleTypeC` (T6030 profile) with the inbox xHCI driver |
| Wi-Fi | ✅ `AppleBcmWifi` (Broadcom BCM4388, `texa`) |
| Bluetooth | ✅ `AppleBcmBluetooth` (BCM4388) |
| Battery | ✅ `AppleSmcBattery`; it sometimes reads "no battery" for a moment |
| Lid and sleep | 🟡 closing the lid turns the panel off and opening it turns it back on, but Windows doesn't enter standby yet |
| SD card reader | ✅ `AppleSdHost` (Genesys Logic GL9755; 50 MHz High Speed, 64-bit ADMA2 via `dart-apcie1`, hotplug MSI) |

| Path | What |
|---|---|
| `target.json` | the `aurora.target.v2` manifest `abg` reads |
| `tools/prepare-disk-macos.sh` | from macOS: shrink APFS, create WINESP/WINDOWS/WINSRC, stage `install.wim`, drivers and `winpe/` on WINSRC (dry run unless `--apply`) |
| `tools/build-winpe.sh` | the installer RAMdisk: `boot.wim` with the AIC HAL extension, AppleNvme and `aurora-j514s-install.cmd`, a test-signing BCD, then `tools/build-winpe-fat-ramdisk.sh` for the FAT/GPT image and its appended form |
| `tools/generate-catalogs-qemu.sh` | driver catalogs from one throwaway QEMU WinPE pass |
| `tools/boot.sh` | the DFU boot runner: `--winpe` to install, `--internal` to boot the installed system |
| `winpe/` | WinPE shell, installer, first-boot `SetupComplete.cmd` and `unattend.xml` |

## The answer file is for bring-up only

`winpe/unattend.xml` makes an install that needs no input at all:

- it skips the network-account requirement (`BypassNRO`) and the OOBE pages;
- it creates a local administrator, `Aurora`, with an **empty password**;
- it signs that account in automatically for the first 99 boots.

That is what lets a J514s go from DFU to a desktop unattended, and it was
needed while OOBE had no working keyboard or trackpad. It also means anyone
with the machine in hand is an administrator. Windows refuses network and
remote sign-in to accounts with an empty password (`LimitBlankPasswordUse`),
so the exposure is local, but do not keep this configuration on a machine
you use for anything else. `SetupComplete.cmd` additionally trusts the
Aurora and WDK test certificates, and the BCD runs with test signing.

To install without it, delete `winpe/unattend.xml` from the kit before
running `prepare-disk-macos.sh`, and `aurora/unattend.xml` from WINSRC if an
earlier run staged it. The installer copies the answer file only when it is
there, and Windows then runs its normal OOBE, which asks for the account and
its password.

To keep an existing install but end the exposure, from an elevated prompt:

```bat
net user Aurora *
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v AutoAdminLogon /t REG_SZ /d 0 /f
```
