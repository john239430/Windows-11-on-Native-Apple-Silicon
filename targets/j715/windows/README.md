# J715 Windows drivers (MacBook Air 15″, M4)

Windows 11 drivers for the MacBook Air 15″ (M4). They work only on that Mac, booted through the J715
hypervisor and Mu build (see [`targets/j715`](../README.md)). That boot stack sets up the hardware these
drivers talk to; without it the devices do not exist and nothing installs.

| Feature | Driver | Download |
| :--- | :--- | :--- |
| Wi‑Fi (WPA2) | [`bcm4388wcx`](drivers/bcm4388wcx) 1.0.0.22, WiFiCx | [bcm4388wcx-j715-1.0.0.22.zip](https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/releases/download/j715-drivers-2026.12.07/bcm4388wcx-j715-1.0.0.22.zip) |
| Bluetooth | [`bcm4388bt`](drivers/bcm4388bt) 1.0.0.6, for Windows' own Bluetooth stack | [bcm4388bt-j715-1.0.0.6.zip](https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/releases/download/j715-drivers-2026.12.07/bcm4388bt-j715-1.0.0.6.zip) |

The internal SSD, every CPU core, the keyboard and the trackpad need no Windows driver on this Mac:
the hypervisor presents them as standard devices that Windows' own drivers run.

## Install

1. Turn on test signing in an elevated prompt and restart: `bcdedit /set testsigning on`.
2. Unzip the download.
3. On your Mac, copy that Mac's own firmware into the unzipped folder:
   `bash copy-firmware.sh /path/to/the/folder`. No Apple or Broadcom firmware is distributed here.
4. On the Windows PC, in an elevated PowerShell in that folder:
   `powershell -ExecutionPolicy Bypass -File .\install.ps1`

`install.ps1` makes a code-signing certificate on that PC, signs the driver and its catalog with it, and
installs the package. Nothing from this repository has to be trusted.

## Build

The downloads contain the driver exactly as built here (not signed), the INF, `makecat16.exe`, the
firmware copy script and `install.ps1`. To build them yourself on macOS or Linux:

```sh
export WINKITS=/path/to/extracted/nuget/packages   # microsoft.windows.wdk.arm64, .sdk.cpp, .sdk.cpp.arm64
export LLVM_BIN=/path/to/llvm/bin                   # clang-cl, lld-link
drivers/bcm4388wcx/build.sh
drivers/bcm4388bt/build.sh
LLVM_MINGW=/path/to/llvm-mingw tools/makecat16/build.sh
```

## Sources and licences

- [`drivers/bcm4388wcx`](drivers/bcm4388wcx): ISC. It is an independent Windows implementation that
  uses the chip, firmware and msgbuf facts of Linux's brcmfmac (Copyright (c) 2010-2014 Broadcom
  Corporation; BCM4388 support by Hector Martin, Daniel Berlin and Michael Reeves, Asahi Linux).
- [`drivers/bcm4388bt`](drivers/bcm4388bt): MIT. Protocol facts from Linux's `hci_bcm4377.c`
  (GPL-2.0-only OR MIT).
- [`drivers/common`](drivers/common), [`tools`](tools): MIT.
