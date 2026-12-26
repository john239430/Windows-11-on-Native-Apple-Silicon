<div align="center">

# Windows 11 on Apple silicon

Windows 11 drivers for Mac computers with Apple silicon.

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Branch: unified-windows](https://img.shields.io/badge/branch-unified--windows-2ea44f.svg)](https://github.com/aurora-silicon/Glass/tree/unified-windows)
[![Platform: Windows 11 ARM64](https://img.shields.io/badge/Windows%2011-ARM64-0078D6.svg)](#which-macs-work)
[![PRs Welcome](https://img.shields.io/badge/PRs-welcome-brightgreen.svg)](CONTRIBUTING.md)

</div>

> [!NOTE]
> A fork of [aurora-silicon/Glass](https://github.com/aurora-silicon/Glass) that adds the
> **MacBook Air 15″ (M4)**, and test builds for the other M4 Macs. Everything else is upstream Glass.
> Last synced with upstream on December 25, 2026: upstream's own M4 bring-up for the MacBook Air 13″, Mac mini
> and 16″ MacBook Pro (built and tested on a computer, not yet started on an M4), one Touch ID driver for every
> Mac from M1 to M6 (verified on the M3 Max and M6), hibernate and Fast Startup, and Touch ID, camera, speakers,
> microphones and the headphone jack on the 16″ MacBook Pro (M3 Max).
>
> What Aurora Silicon has for the M4 now: [December 24](targets/j715/upstream-2026-12-24.md) and
> [December 25, 2026](targets/j715/upstream-2026-12-25.md).

> [!WARNING]
> Experimental. Windows needs test signing (`bcdedit /set testsigning on`) and can
> crash, lose data, or need recovery. Use a spare Windows installation and keep backups.

## Which Macs work

● Works  ◐ Partly works  ○ Not yet  — Not available on this Mac

|  | MacBook Air<br>13″ M5 | MacBook Pro<br>16″ M3 Max | MacBook Pro<br>14″ M3 Pro | MacBook Pro<br>14″ M6 | MacBook Air<br>15″ M4 | MacBook Air<br>13″ M1 | MacBook Pro<br>14″ M5 Pro | MacBook Pro<br>14″ M2 Pro |
| :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| Starts from the internal SSD | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | [●](targets/j715/windows/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) |
| All CPU cores | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AicHal) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AicHal) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AicHal) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | [●](targets/j715/windows/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AicHal) | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AicHal) |
| Hyper‑V and WSL2 | [●](https://github.com/aurora-silicon/aura/tree/unified-windows) | [●](https://github.com/aurora-silicon/aura/tree/unified-windows) | ○ | [●](https://github.com/aurora-silicon/aura/tree/unified-windows) | ○ | [●](https://github.com/aurora-silicon/aura/tree/unified-windows) | ○ | ○ |
| Graphics: DirectX 12, DirectX 11, Vulkan | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | ◐ | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | ○ | ◐ |
| Built-in display | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | ◐ | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | ◐ | ◐ |
| Keyboard and trackpad | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/drivers/m6input) | [●](targets/j715/windows/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSpi3Diag) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) |
| Touch ID | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMesaBio) | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMesaBio) | ○ | ○ | ○ | ○ |
| Wi‑Fi | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriWifi) | [●](https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/releases/download/j715-drivers-2026.12.07/bcm4388wcx-j715-1.0.0.22.zip) | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmWifi) | ○ | ◐ |
| Bluetooth | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriBluetooth) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmBluetooth) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmBluetooth) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriBluetooth) | [●](https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/releases/download/j715-drivers-2026.12.07/bcm4388bt-j715-1.0.0.6.zip) | ○ | ○ | ◐ |
| FaceTime HD camera | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleIsp) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleIsp) | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleIsp) | ○ | ○ | ○ | ○ |
| Neural Engine | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAne) | ◐ | ○ | ◐ | ○ | ○ | ○ | ○ |
| Video encode and decode | ◐ | ◐ | ○ | ◐ | ○ | ○ | ○ | ○ |
| Battery | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) |
| Keyboard backlight | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleKbdBacklight) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleKbdBacklight) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleKbdBacklight) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleKbdBacklight) | [◐](targets/j715/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleKbdBacklight) | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleKbdBacklight) |
| Sensors, fans and lid | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcSensors) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcSensors) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcSensors) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcGpio) | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcSensors) | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmc) |
| CPU speed control | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCpuFreqPep) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCpuFreqPep) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCpuFreqPep) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCpuFreqPep) | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCpuFreqPep) | ◐ | ○ |
| USB‑C | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleTypeC) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleTypeC) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleTypeC) | ◐ | ◐ | ◐ | ◐ | ◐ |
| Thunderbolt and USB4 | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleUsb4) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleUsb4) | ○ | ◐ | ○ | ○ | ○ | ◐ |
| SD card slot | — | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSdHost) | ◐ | — | — | ○ | ◐ |
| Speakers and microphones | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAopAudio) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMcaAudio) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMcaAudio) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAopAudio) | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMcaAudio) | ○ | ○ |
| Sleep | ◐ | ◐ | ○ | ○ | ○ | ○ | ○ | ○ |
| Starts without test signing | ○ | ○ | ○ | ○ | ○ | ○ | ○ | ○ |

Click a ● to get that driver. On the MacBook Air 15″ (M4), Wi‑Fi and Bluetooth are downloads
and its other ● need no Windows driver; it needs the M4 boot stack ([targets/j715](targets/j715/README.md);
source in this fork's [aura](https://github.com/john239430/aura/tree/m4-windows) and [mu](https://github.com/john239430/mu/tree/m4-windows)). On the other Macs, a ● opens the driver's source in upstream
Glass.

On the MacBook Air 15″ (M4), Windows draws its desktop on the M4 GPU with this fork's driver. Vulkan and
OpenGL run on it, and DirectX 11 apps at feature level 10_1; DirectX 12 doesn't run yet. Windows lists one
GPU, "Apple M4 Metal Graphics". The GPU starts at its base clock, 338 MHz; it also runs at 1,470 MHz with every
result exact, and will speed up by itself once the Mac reads the chip's temperatures. Glass's own GPU driver
now runs compute, draws and runs Vulkan on the M4 GPU from Windows (December 26, 2026): every result exact,
every picture pixel-exact. A GPU fault now stops only the program that caused it. DirectX 12 and
DirectX 11 run on it too, every result exact (December 26). The desktop on it is next.

Have another Mac with M4? The MacBook Air 13″, MacBook Pro 14″, iMac and Mac mini are ready to test:
[help test](targets/m4/README.md).

## Every Mac with Apple silicon

<details>
<summary><strong>MacBook Neo</strong> · 1 model</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| MacBook Neo (A18 Pro, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |

</details>

<details>
<summary><strong>MacBook Air</strong> · 9 models</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| MacBook Air (M1, 2020) | In progress · upstream Glass | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSpi3Diag) | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmWifi) | ○ | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMcaAudio) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ○ |
| MacBook Air 13″ (M2, 2022) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Air 15″ (M2, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Air 13″ (M3, 2024) | In progress · upstream Glass | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | ○ | ◐ | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) |  |  |  |  |  |  |
| MacBook Air 15″ (M3, 2024) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Air 13″ (M4, 2025) | Ready to test · [help test](targets/m4/README.md) |  |  |  |  |  |  |  |  |  |  |
| MacBook Air 15″ (M4, 2025) | In progress · [this fork](targets/j715/README.md) | [●](targets/j715/windows/README.md) | ◐ | ◐ | [●](targets/j715/windows/README.md) | [●](https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/releases/download/j715-drivers-2026.12.07/bcm4388wcx-j715-1.0.0.22.zip) | [●](https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/releases/download/j715-drivers-2026.12.07/bcm4388bt-j715-1.0.0.6.zip) | ○ | ○ | ◐ | ○ |
| MacBook Air 13″ (M5, 2026) | Works | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriBluetooth) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleIsp) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAopAudio) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ◐ |
| MacBook Air 15″ (M5, 2026) | Works | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriBluetooth) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleIsp) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAopAudio) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ◐ |

</details>

<details>
<summary><strong>MacBook Pro</strong> · 32 models</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| MacBook Pro 13″ (M1, 2020) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M1 Pro, 2021) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M1 Max, 2021) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M1 Pro, 2021) | In progress · upstream Glass | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSpi3Diag) | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmWifi) |  |  |  |  |  |
| MacBook Pro 16″ (M1 Max, 2021) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 13″ (M2, 2022) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M2 Pro, 2023) | In progress | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | ◐ | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | ◐ | ◐ | ○ | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ○ |
| MacBook Pro 14″ (M2 Max, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M2 Pro, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M2 Max, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M3, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M3 Pro, 2023) | Works | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmBluetooth) |  | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMcaAudio) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) |  |
| MacBook Pro 14″ (M3 Max, 14‑core CPU, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M3 Max, 16‑core CPU, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M3 Pro, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M3 Max, 14‑core CPU, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M3 Max, 16‑core CPU, 2023) | Works | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmBluetooth) | ◐ | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ○ |
| MacBook Pro 14″ (M4, 2024) | Ready to test · [help test](targets/m4/README.md) |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M4 Pro, 2024) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M4 Max, 2024) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M4 Pro, 2024) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M4 Max, 2024) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M5, 2025) | In progress · upstream Glass | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | ◐ | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmBluetooth) |  |  |  |  |
| MacBook Pro 14″ (M5 Pro, 2026) | In progress | ◐ | ○ | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | ○ | ○ | ○ | ○ | ◐ | ○ |
| MacBook Pro 14″ (M5 Max, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M5 Pro, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M5 Max, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ OLED (M5 Pro, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ OLED (M5 Max, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ OLED (M5 Pro, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ OLED (M5 Max, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M6, 2026) | Works | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/drivers/m6input) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriBluetooth) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleIsp) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAopAudio) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ○ |

</details>

<details>
<summary><strong>Mac mini</strong> · 7 models</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| Mac mini (M1, 2020) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac mini (M2, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac mini (M2 Pro, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac mini (M4, 2024) | Ready to test · [help test](targets/m4/README.md) |  |  |  |  |  |  |  |  | — |  |
| Mac mini (M4 Pro, 2024) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac mini (M5 Pro, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac mini (M6, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |

</details>

<details>
<summary><strong>iMac</strong> · 7 models</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| iMac 24″ (M1, two ports, 2021) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M1, four ports, 2021) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M3, two ports, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M3, four ports, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M4, two ports, 2024) | Ready to test · [help test](targets/m4/README.md) |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M4, four ports, 2024) | Ready to test · [help test](targets/m4/README.md) |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M6, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |

</details>

<details>
<summary><strong>Mac Studio</strong> · 8 models</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| Mac Studio (M1 Max, 2022) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M1 Ultra, 2022) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M2 Max, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M2 Ultra, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M4 Max, 2025) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M3 Ultra, 2025) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M5 Max, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M5 Ultra, 2026) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |

</details>

<details>
<summary><strong>Mac Pro</strong> · 1 model</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| Mac Pro (M2 Ultra, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |

</details>

## For developers

<details>
<summary><strong>Repositories and branches</strong></summary>

> [!IMPORTANT]
> Windows work across Aurora Silicon lives on the **`unified-windows`** branch. The old per-board
> branches (`j813-windows`, `j516c-windows`, `j804-windows`) are merged and retired. `aura`'s `main`,
> `mesa`'s `aurora-wip` and `speakerguardd`'s `main` track the Linux stack.

| Repository | Windows Branch | Role in the Stack |
| :--- | :--- | :--- |
| [`aurora-silicon/Glass`](https://github.com/aurora-silicon/Glass/tree/unified-windows) *(this repo)* | **`unified-windows`** | Windows 11 ARM64 kernel drivers, `AicHal`, Borealis GPU KMD/UMD, companion apps, and host test suites |
| [`aurora-silicon/aura`](https://github.com/aurora-silicon/aura/tree/unified-windows) | **`unified-windows`** | EL2 bootloader and Windows hypervisor (`FEAT_NV2`, M1 `SW-vEL2`, vGIC / GICv2m, hardware handoff, USB proxy) |
| [`aurora-silicon/mu`](https://github.com/aurora-silicon/mu/tree/unified-windows) | **`unified-windows`** | Project Mu UEFI firmware, AuroraBios setup/NVRAM/USB boot, AuroraCSM (x86/x86_64 CSM), and per-Mac ACPI tables |
| [`aurora-silicon/mesa`](https://github.com/aurora-silicon/mesa/tree/unified-windows) | **`unified-windows`** | Borealis user-mode GPU drivers: Vulkan 1.4 (`vulkan_asahi.dll`), ARM64X D3D12 (`AuroraD3D12.dll`), D3D11, and OpenGL |
| [`aurora-silicon/speakerguardd`](https://github.com/aurora-silicon/speakerguardd/tree/unified-windows) | **`unified-windows`** | Speaker protection & voicing engine (`sgv2-core`, `aurora-speaker-tuning`, Windows Audio APO `sgv2_apo.dll`, and `speakerguardd.exe` lease supervisor) |
| [`aurora-silicon/aurora-installer`](https://github.com/aurora-silicon/aurora-installer) | **`main`** | Extracts per-machine macOS vendor firmware (`ESP:\vendorfw\`) for Windows and Linux |
| [`john239430/aura`](https://github.com/john239430/aura/tree/m4-windows) *(this fork's)* | **`m4-windows`** | The M4 Macs' hypervisor: native launch from the SSD, emulated NVMe, USB keyboard and Precision Touchpad (fitted to each trackpad), Wi-Fi/BT handoff, CPU clocks, battery |
| [`john239430/mu`](https://github.com/john239430/mu/tree/m4-windows) *(this fork's)* | **`m4-windows`** | Mu for the six M4 Macs (`MacBookAir15M4`, `MacBookAir13M4`, `MacBookPro14M4`, `iMac24M4`, `iMac24M4TwoPort`, `MacMini2024`) |

Clone the complete Windows stack on the exact matching branches:

```sh
git clone -b unified-windows https://github.com/aurora-silicon/Glass.git
git clone -b unified-windows https://github.com/aurora-silicon/aura.git
git clone -b unified-windows https://github.com/aurora-silicon/mu.git
git clone -b unified-windows https://github.com/aurora-silicon/mesa.git
git clone -b unified-windows https://github.com/aurora-silicon/speakerguardd.git
git clone -b main            https://github.com/aurora-silicon/aurora-installer.git
```

</details>

<details>
<summary><strong>Highlights and benchmarks</strong></summary>

- **Borealis GPU Stack & Universal PMP:** Unified WDDM driver (`AppleAgxWddm`), universal M1–M6 Power Management Processor (`ApplePmp` `1.0.8.0`), and Mesa Borealis (Vulkan 1.4, ARM64X D3D12, D3D11, OpenGL) — hardware DWM, AppContainer/UWP apps, **120 Hz ProMotion HDR**, Mesh Shaders + Ray Query, G15C hardware `SOFT_FAULTS` & Gen9 depth compression, WDDM 2.4 Task Manager GPU temperature, and USB-C DP Alt-Mode external displays (`AppleDisplayExt` + `AppleDisplayExtIdd`).
- **Unified M-Series Deep Sleep (S0ix & S4):** Unified M1–M6 Modern Standby coordinator (`AppleCpuFreqPep` + Aura `HV_HVC_AURASLP` + SLC ways-off / retained-multicast + cluster power-gating + zero standby spin loops + HID lid/power buttons + keyboard backlight idle-off) and S4 hibernation — hardware-verified across consecutive S0ix cycles on `j813` (`10.63 W → 3.70 W`, `−65%`) and `j516c` (`26.46 W → 11.27 W`), plus S4 hibernate/resume on `j516c`.
- **UEFI Secure Boot, Measured Boot & SEP Attestation:** Full Secure Boot (with AuroraBios toggle & CSM lockout policy) and Measured Boot across `aura`/`mu`, paired with Glass's universal read-only `AppleSepAttest` (`ACPI\AURASEC0`) driver and `aurora-attest` CLI collector.
- **Hyper-V & WSL2:** Nested virtualization on M3/M5/M6 (`FEAT_NV2`) and **M1 (`SW-vEL2`)** with emulated GICv3 / GICv2m PCIe MSI and a persistent AuroraBios toggle.
- **AuroraBios & AuroraCSM:** Native HiDPI UEFI setup with ESP NVRAM, USB/PXE boot, and an x86/x86_64 BIOS & UEFI CSM powered by an AArch64 hardware-TSO JIT.
- **Haptic Force Touch & `AuroraControl`:** Native Windows 11 Haptic Precision Touchpad, Taptic Engine Force Touch, palm rejection, Fn/Globe HID TLC, and a companion control panel for trackpad, backlight, fans, thermals, DVFS, and 80% charge limit.
- **Daily-Driver I/O:** Async NVMe (with per-partition LBA fence), Wi-Fi 6/7 (up to **400+ Mbps**) & Bluetooth, **40 Gbps USB4/TBIP Ethernet** & Thunderbolt eGPU ReBAR, protected speaker audio (`AppleAopAudio` / `AppleMcaAudio` + `speakerguardd` v2), GL9755 SD card reader (`AppleSdHost`), FaceTime camera, Neural Engine, ADT-capped DVFS, and hardware TSO.
- **MIT-Licensed & Host-Testable:** All Glass drivers are MIT-licensed, with **47 portable C11 host test suites** (`tools/driver test all`) runnable on Linux or macOS without a Mac or WDK.

#### Verified Windows 11 ARM64 benchmarks

| Mac Model | Board / SoC | Geekbench 7 CPU (SC / MC) | Geekbench 7 GPU (Vulkan) | GravityMark 1.89 Vulkan (`2560×1440`, 200k) |
| :--- | :--- | :--- | :--- | :--- |
| **MacBook Pro 16" (M3 Max, 16C / 40c G15C)** | `j516c` / `T6031` | **2,348 / 22,349** (`90.5%` of macOS, `9.52×` scaling) — [result](https://browser.geekbench.com/v7/cpu/1038053) | **109,188** (`108.6%` of macOS OpenCL, `109.2%` of RTX 4060) — [result](https://browser.geekbench.com/v7/gpu/515513) | **16,934** (**101.4 FPS**, Scene 3 `118.1 FPS`; `13.30 TFLOPS FP32` / `355.5 GB/s`) |
| **MacBook Air 13" (M5, 10C / 10c G17G)** | `j813` / `T8142` | **2,958 / 11,907** — [result](https://browser.geekbench.com/v7/cpu/1038891) | **44,295** (`~110.7%` of macOS M5 Metal) — [result](https://browser.geekbench.com/v7/gpu/515521) | **9,242** (**55.3 FPS**, `90.2%` of macOS M5 Air Metal) |

</details>

<details>
<summary><strong>Architecture</strong></summary>

Apple Silicon Macs do not expose standard PC/SBSA ACPI, PCIe, or GPU interfaces.
Glass sits at the Windows 11 ARM64 OS boundary on top of `aura`, `mu`, and `mesa`:

```mermaid
flowchart TB
    iboot["Apple iBoot (1TR custom boot object)"]
    aura["aura (unified-windows) — EL2 Hypervisor, NV2 / vGIC, Hardware Handoff, USB Proxy"]
    mu["mu (unified-windows) — Project Mu UEFI, Per-Mac ACPI / CSRT / MADT / SMBIOS"]
    win["Windows 11 ARM64 Kernel & User Mode"]

    subgraph glass["Glass (unified-windows, MIT)"]
        hal["AicHal · AppleCpuFreqPep · AppleTso"]
        gfx["Borealis Drivers — AppleAgxWddm (Unified WDDM Render + DCP Display)"]
        g16["AppleAgxWddm J715 backend (fork) — agx16 G16G firmware session (g16/) + agxw_g16_boot + agxw_g16_job · boot probe ran on the Air; WDDM 2 compute built, first hardware run next"]
        io["AppleNvme · AppleMtpHid · AppleIsp · AppleAne · AppleAvd / AppleAve"]
        net["Wireless (AppleCentauri* / AppleBcm*) · SMC / AOP Sensors · USB-C / USB4 · SDHost"]
        um["Borealis UMD (umd/ AuroraD3D11Triton) · apps/ (AuroraControl, AuroraFanControl)"]
    end

    mesa["mesa (unified-windows) — Borealis UMDs: AuroraD3D12.dll (ARM64X), AuroraD3D11, vulkan_asahi.dll, OpenGL"]

    iboot --> aura --> mu --> win
    win --- hal
    win --- gfx
    win --- io
    win --- net
    win --- um
    gfx <--> mesa
    gfx --- g16
```

The M4 MacBook Air (`j715`) boots through its own hypervisor and Mu builds; its
boot chain and driver map are drawn in [`targets/j715/`](targets/j715/README.md).

</details>

<details>
<summary><strong>Driver status by Mac</strong></summary>

| Mac Model | Board | SoC / GPU | Status | Working Highlights |
| :--- | :--- | :--- | :--- | :--- |
| **MacBook Air 13" / 15" (M5)** | `j813` / `j815` | `T8142` / G17G | Primary | Native D3D12/D3D11/Vulkan GPU, `ApplePmp`, DP Alt-Mode external display, Modern Standby S0ix, Secure Boot + SEP attestation, Hyper-V/WSL2, NVMe, Force Touch, N1 Wi-Fi 6/7 & BT, protected 6-ch AOP audio, USB4/eGPU, Camera, NPU, Sensors, DVFS |
| **MacBook Pro 16" (M3 Max)** | `j516c` | `T6031` / G15C | Primary | 120 Hz ProMotion HDR GPU (Mesh/Ray Query, G15C `SOFT_FAULTS`), `ApplePmp` dynamic floor, Modern Standby S0ix + S4 hibernation, Secure Boot + SEP attestation, Hyper-V/WSL2, NVMe, Force Touch, 350–400+ Mbps Wi-Fi & BT, 40 Gbps USB4Net/eGPU, Dual Fans, DVFS & TSO |
| **MacBook Pro 14" (M3 Pro)** | `j514s` | `T6030` / G15S | Full desktop | `AppleAgxWddm` G15S GPU (D3D12/D3D11/Vulkan/OpenGL) + internal display, `AicHal`, NVMe, MTP input, `AppleMcaAudio` speakers & mic, `AppleSdHost` GL9755 SDXC, USB-C, Broadcom Wi-Fi/BT, SMC/Battery/Sensors, DVFS & TSO ([`targets/j514s/`](https://github.com/aurora-silicon/Glass/blob/unified-windows/targets/j514s/README.md)) |
| **MacBook Pro 14" (M6)** | `j804` | `T8152` / G18G | Carrier desktop | 120 Hz VRR/HDR10 GPU, Hyper-V/WSL2, carrier AHCI (unified 4-tier `AppleNvme`/`AicHal`/`AppleMtpHid`/`AppleTypeC` built, pending HW sign-off), Force Touch, N1 Wi-Fi/BT, Camera, Audio, AOP Sensors, Touch ID, CPPC v3 DVFS ([`targets/j804/`](https://github.com/aurora-silicon/Glass/blob/unified-windows/targets/j804/windows/README.md)) |
| **MacBook Air 13" (M1)** | `j313` | `T8103` / G13G | Active bring-up | Windows 11 desktop, native AIC1 + `SW-vEL2` Hyper-V/WSL2, G13G `AppleAgxWddm` + Direct DCP merged, NVMe, SPI3 keyboard/trackpad, BCM4378 Wi-Fi, USB-C xHCI, `AppleMcaAudio` + `speakerguardd` v2 interlock, SMC/Battery, DVFS & TSO |
| **MacBook Pro 16" (M1 Pro)** | `j316s` | `T6000` / G13S | Driver bring-up | `AicHal`, `AppleNvme`, `AppleCpuFreqPep`, `AppleDart`, and 120 Hz ProMotion `AppleAgxWddm`/`AppleDisplay` merged in Glass; companion `aura`/`mu`/`mesa` PRs WIP |
| **MacBook Air 13" (M3)** | `j613` | `T8122` / G15G | Bring-up | `AicHal`/`AppleAic`, `AppleNvme` (`T8122`), `AppleSmcGpio` MTP reset pin, and `AppleMtpHid` WinPE relative mouse merged (`#154`) |
| **MacBook Pro 14" (M5)** | `j704` | `T8142` / G17G | Bring-up | Windows 11 boots from internal NVMe with keyboard/trackpad, BCM4388 Wi-Fi/BT, and GPU on locally modified or out-of-tree drivers (unmodified Glass drivers not yet tested); `AppleAgxWddm` J704 profile (`#129`) merged, pending HW sign-off; companion `mu` PR WIP |
| **MacBook Pro 14" (M5 Pro)** | `j714s` | `T6050` | Bring-up | Upstream's canonical drivers (its `targets/j714s` driver fork is retired): NVMe, interrupts, CPU frequency, USB-C and USB4 ([`targets/j714s/`](https://github.com/aurora-silicon/Glass/blob/unified-windows/targets/j714s/windows/README.md)) |
| **MacBook Pro 14" (M2 Pro)** | `j414s` | `T6020` / G14S | Reference | Reference bring-up profile ([`targets/j414s/`](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j414s/)) |
| **MacBook Air 15" (M4)** *(this fork)* | `j715` | `T8132` / G16G | Bring-up (this fork) | [`targets/j715/`](targets/j715/README.md): Windows on the internal SSD (first start with no Mac attached, 2026-12-07), Wi-Fi/BT, keyboard + Precision Touchpad, Vulkan/OpenGL on the GPU with 32 GB of unified memory reported, DWM on the M4 with Direct3D 10.1, Vulkan 1.4 and OpenGL 4.6 (companion drivers); `AppleAgxWddm` G16G: boot probe ran on the Air (2026-12-11), WDDM 2 render-only start + compute job backend built · Boot stack: [`aura`](https://github.com/john239430/aura/tree/m4-windows) + [`mu`](https://github.com/john239430/mu/tree/m4-windows) (`m4-windows`) |
| **MacBook Air 13", MacBook Pro 14", iMac, Mac mini (M4)** *(this fork)* | `j713` `j604` `j623` `j624` `j773g` | `T8132` / G16G | Test builds (this fork) | [`targets/m4/`](targets/m4/README.md): the J715's stack with each Mac's board, trackpad and Wi-Fi module; untested · Boot stack: [`aura`](https://github.com/john239430/aura/tree/m4-windows) + [`mu`](https://github.com/john239430/mu/tree/m4-windows) (`m4-windows`) |

> [!NOTE]
> Sibling Macs on the same SoC (such as the M5 Pro and Max variants, the 14″ M3 Max `j514c`/`j514m` or the
> 16″ M3 Pro `j516s`) share most of their hardware but are untested unless listed above. The M4 Macs are in
> this fork: the MacBook Air 15″ (`j715`) is in bring-up, the other M4 Macs have test builds. Upstream Glass
> now has its own M4 bring-up for the MacBook Air 13″, Mac mini and 16″ MacBook Pro (M4 Pro and Max), built
> and tested on a computer but not yet started on an M4; it lists the MacBook Air 15″ as untested. A18 Pro Macs
> are not yet supported.

**Status:** `✅` Working (hardware-verified on Windows 11 ARM64) · `🟡` Partial / in bring-up · `❌` Not yet supported · `—` Not applicable

**Unification:** `🟢 Unified` Single canonical Glass driver & bring-up contract across applicable Macs · `🔀 HW Split` Distinct silicon/bus/radio IP (separate drivers where hardware genuinely differs; shared core where possible) · `⚠️ Divergent` Carrier-emulated, out-of-tree, or board-specific driver/bring-up path still needing unification onto the canonical Glass driver

| Subsystem | Canonical Driver & Unification | M5 MacBook Air (`j813` / `j815`) | M3 Max MacBook Pro (`j516c`) | M6 MacBook Pro (`j804`) | M1 MacBook Air (`j313`) | M4 MacBook Air 15″ (`j715`, this fork) |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Windows 11 Boot & Internal NVMe** | 🟢 **Unified** *(J804 direct pending HW sign-off)*<br>Target: `AppleNvme.sys` (`ACPI\NTAS2002`/`2003`/`2004` via Mu `AcpiAnsPublisher`) | ✅ `AppleNvme.sys`<br>Direct `ACPI\NTAS2003` (`AcpiAnsPublisher`, T8142 ANS2 + SART3, QD=64 async, per-partition LBA fence `#143`) | ✅ `AppleNvme.sys`<br>Direct `ACPI\NTAS2003` (`AcpiAnsPublisher`, T6031 ANS2 + SART3 async, S4 dump/hibernation + LBA fence) | 🟡 `AppleNvme.sys` (`ACPI\NTAS2004`, SART4 + ASCWrap-v8 via 4-tier `mu-build j804`, pending HW sign-off)<br>Legacy fallback: ✅ inbox `storahci.sys` over Aura carrier AHCI (`AHC0`) | ✅ `AppleNvme.sys`<br>Direct `ACPI\NTAS2002` (`AcpiAnsPublisher`, T8103 ANS2 + SART2 async) | ✅ Inbox `stornvme`<br>aura emulates a PCI NVMe controller over ANS |
| **CPU / SMP & Interrupts** | 🟢 **Unified** *(J804 bare-metal pending HW sign-off)*<br>Target: `HalExtAppleInterruptController.dll` (`AicHal`, CSRT `ACPI\APPL0008`) bare-metal + Aura vGICv3 under HV | ✅ `AicHal` / inbox GICv3 (HV)<br>CSRT `APPL0008` + AIC3 (10 cores); Aura EL2 emulated GICv3 when Hyper-V is armed | ✅ `AicHal` / inbox GICv3 (HV)<br>CSRT `APPL0008` + AIC3 + V2m MSI (16 cores); Aura EL2 emulated GICv3 + GICv2m under Hyper-V | 🟡 `AicHal` (`T815AIC3` CSRT + 16 aliases + MSI `[1879, 1975)` in 4-tier `T8152FamilyPkg`, pending HW sign-off)<br>✅ Aura EL2 vGICv3 + GICv2m under Hyper-V / carrier (12 cores) | ✅ `AicHal` / inbox GICv3 (HV)<br>CSRT `APPL0008` + native AIC1 passthrough + `apcie0` V2m MSI (8 cores); Aura GICv3 + GICv2m under `SW-vEL2` | ✅ aura vGICv3 (10 cores)<br>No `AicHal`, no kernel patches |
| **Virtualization (Hyper-V / WSL2)** | 🔀 **HW Split**<br>Aura EL2 `FEAT_NV2` (M2–M6) or `SW-vEL2` (M1) + emulated GICv3 / GICv2m | ✅ Aura EL2 `FEAT_NV2` + inbox `hvaa64.exe`<br>HW `FEAT_NV2` + emulated GICv3 (`HypervisorPresent=True`, AuroraBios toggle) | ✅ Aura EL2 `FEAT_NV2` + inbox `hvaa64.exe`<br>HW `FEAT_NV2` + emulated GICv3 + GICv2m PCIe MSI (Wi-Fi/BT/SDXC active, AuroraBios toggle) | ✅ Aura EL2 `FEAT_NV2` + inbox `hvaa64.exe`<br>HW `FEAT_NV2` + carrier vGICv3/GICv2m + 4 KiB Shadow Stage-2 (12 cores + 120 Hz GPU) | ✅ Aura EL2 `SW-vEL2` + inbox `hvaa64.exe`<br>Software Virtual-EL2 (`T8103` lacks HW NV2) + emulated GICv3 + GICv2m (8-core Hyper-V + WSL2 Linux 6.18) | ❌ Not yet |
| **Display & Scanout** | ⚠️ **Divergent**<br>Target: `AppleAgxWddm.sys` unified DCP + render (`AppleDisplayExt.sys` `AURA8181` + `AppleDisplayExtIdd.dll` for USB-C DP Alt-Mode) | ✅ `AppleAgxWddm.sys` + `AppleDisplayExt`/`Idd`<br>Direct `ACPI\AURA8171` (unified DCP RTKit + HW cursor, 60 Hz, S0ix/S4) + USB-C DP Alt-Mode external display (`#97`/`#123`); split `AppleDisplay.sys` also supported | ✅ `AppleAgxWddm.sys`<br>Direct `ACPI\AURA6031` (`GPUF.asl`, unified DCP 27.2 RTKit + IRQ + HW cursor, 120 Hz ProMotion HDR, S0ix/S4) | ⚠️ ✅ `g18wddm.sys` + Aura carrier DCP<br>Carrier DCP scanout (`SsdtGpu0Scn.asl`) + out-of-tree `g18wddm.sys` (`ACPI\AGHN0001`, 120 Hz VRR / HDR10; gated on private G18G recipes) | 🟡 `AppleDisplay.sys` / `AppleAgxWddm.sys` (`#100` merged)<br>Direct DCP + G13G merged in Glass; Aura EL2 30bpp shadow FB / Mu 32bpp BGRA DCP fallback | 🟡 Companion GPU driver on `ACPI\NTAS0070`<br>Frames on the iBoot framebuffer, copied to the panel by aura; no DCP driver yet |
| **3D GPU (D3D12 / D3D11 / Vulkan / DWM)** | ⚠️ **Divergent**<br>Target: `AppleAgxWddm.sys` + Mesa Borealis (`AuroraD3D12.dll` ARM64X, `AuroraD3D11`, `vulkan_asahi.dll`) | ✅ `AppleAgxWddm.sys` + Mesa Borealis<br>Direct `ACPI\AURA8171` G17G (`44,295` GB7 Vulkan, `55.3 FPS` GravityMark, WDDM 2.4 temp, `ApplePmp` client, `REGION_C` thermal DVFS) | ✅ `AppleAgxWddm.sys` + Mesa Borealis<br>Direct `ACPI\AURA6031` G15C (`109,188` GB7 Vulkan, `101.4 FPS` GravityMark, `13.30 TFLOPS` / `355.5 GB/s`, HW `SOFT_FAULTS`, Gen9 depth comp, `ApplePmp` floor) | ⚠️ ✅ Out-of-tree `g18wddm.sys` + Mesa<br>Carrier-mediated `ACPI\AGHN0001` (`SsdtGpu0.asl`) G18G + Mesa (`d3d10umd`/`zink`/`hk`; Mesa D3DKMT-first ready for `AppleAgxWddm` G18G) | 🟡 `AppleAgxWddm.sys` (`#100` merged)<br>G13G v27.2 unified GPU (`ACPI\NTAS0024`) merged in Glass; live desktop validation WIP | 🟡 Companion WDDM 1.2 driver + Mesa (DWM, D3D11 at FL 10_1, Vulkan 1.4, OpenGL 4.6)<br>`AppleAgxWddm` G16G port: boot probe ran, WDDM 2 compute built |
| **Power Management Coprocessor (PMP)** | 🟢 **Unified** *(M1–M6 live ADT)*<br>`ApplePmp.sys` (`1.0.8.0`, `ACPI\AURAPMP0` via Mu `AuraPmpPublisher`) | ✅ `ApplePmp.sys`<br>Direct `ACPI\AURAPMP0` (`'PMPH'` live-ADT handoff, T8110 DART, boot-dev pre-seed, `AppleAgxWddm` handshake, S0ix/D3) | ✅ `ApplePmp.sys`<br>Direct `ACPI\AURAPMP0` (`'PMPH'` live-ADT handoff, dynamic CPU/GPU memory floor `52.6 → 132.5 GB/s`, `DISP_INT=VMAX`, S0ix/S4) | 🟡 `ApplePmp.sys`<br>Universal M1–M6 ADT handoff supported; pending live J804 HW sign-off | 🟡 `ApplePmp.sys`<br>Universal T8020/T6000/T8110 DART + ADT handoff ready; pending J313 HW sign-off | ❌ Not yet |
| **Keyboard, Trackpad & Force Touch Haptics** | 🟢 **Unified** *(MTP; J804 direct pending HW sign-off)* · 🔀 **HW Split** *(M1 SPI3)*<br>Target: `AppleMtpHid.sys` (`ACPI\NTAS0050`) · `AppleSpi3Diag.sys` (`ACPI\NTAS0001`) | ✅ `AppleMtpHid.sys`[^extfw]<br>Direct `ACPI\NTAS0050` (MTP DockChannel + RTKit + SMC AFE reset; Win11 Haptic PTP, Force Touch, palm/DWT, `AuroraControl`) | ✅ `AppleMtpHid.sys`[^extfw]<br>Direct `ACPI\NTAS0050` (MTP DockChannel + RTKit; Win11 Haptic PTP, Force Touch, palm/DWT, `AuroraControl`) | 🟡 `AppleMtpHid.sys`[^extfw] (`ACPI\NTAS0050`, native SCM-over-RTKit 5-window transport + Aura `j804-v1` handoff, pending HW sign-off)<br>Legacy fallback: ✅ `m6input.sys` (`ACPI\NTAS2040`, deprecated) | ✅ `AppleSpi3Diag.sys` (`0.22.0.0`)<br>Direct `ACPI\NTAS0001` (hardware uses SPI3, not MTP; unified T8103/T6000 SPI3 keyboard + multitouch trackpad) | ✅ Inbox USB HID keyboard + Precision Touchpad<br>Emulated by aura over MTP |
| **Wi-Fi** | 🔀 **HW Split** *(shared `AppleWifiCommon`)*<br>N1: `AppleCentauriBus.sys` + `AppleCentauriWifi.sys`<br>Broadcom: `AppleBcmWifi.sys` (native PCIe) | ✅ `AppleCentauriBus.sys` + `AppleCentauriWifi.sys` + `AppleWifiCommon`[^fw]<br>`ACPI\AURA8130` bus owner → child PDO `PCI\106B:1902` (WiFiCx, N1 Wi-Fi 6/7, WPA2-Enterprise, regdomain) | ✅ `AppleBcmWifi.sys` + `AppleWifiCommon`[^extfw]<br>Native `PNP0A08` PCIe `PCI\14E4:4434` (Aura PCIe + V2m MSI; Jura/BCM4388 WiFiCx, 350–400+ Mbps WAN, mesh/roam, regdomain) | ✅ `AppleCentauriBus.sys` + `AppleCentauriWifi.sys` + `AppleWifiCommon`[^fw]<br>Unified `ACPI\AURA8130` (`J804BoardPkg/N1.asl`; legacy `ACPI\AURA8040` compat alias kept) → child PDO `PCI\106B:1902` (WiFiCx, N1, regdomain) | ⚠️ ✅ `AppleBcmWifi.sys` + `AppleWifiCommon`[^extfw]<br>Native `PNP0A08` PCIe (`apcie0` + V2m MSI; BCM4378 `14E4:4425`, 802.11ax — `DEV_4425` INF binding pending re-merge on `unified-windows`) | ✅ [`bcm4388wcx`](targets/j715/windows/README.md) (BCM4388, WiFiCx)[^extfw] |
| **Bluetooth** | 🔀 **HW Split**<br>N1: `AppleCentauriBus.sys` + `AppleCentauriBluetooth.sys`<br>Broadcom: `AppleBcmBluetooth.sys` (native PCIe) | ✅ `AppleCentauriBus.sys` + `AppleCentauriBluetooth.sys`[^fw]<br>`ACPI\AURA8130` bus owner → child PDO `PCI\106B:1903` (N1 HCI + LE) | ✅ `AppleBcmBluetooth.sys`[^extfw]<br>Native `PNP0A08` PCIe `PCI\14E4:5F72` (Aura PCIe + V2m MSI; Jura HCI, with & without Hyper-V) | ✅ `AppleCentauriBus.sys` + `AppleCentauriBluetooth.sys`[^fw]<br>Unified `ACPI\AURA8130` (`J804BoardPkg/N1.asl`; `ACPI\AURA8040` compat alias) → child PDO `PCI\106B:1903` (N1 HCI + LE) | ❌ Not yet<br>Native `PNP0A08` PCIe (`PCI\14E4:5F69` BCM4378 BT WIP in `AppleBcmBluetooth.sys`) | ✅ [`bcm4388bt`](targets/j715/windows/README.md) (BCM4388 HCI)[^extfw] |
| **Camera (FaceTime HD)** | 🟢 **Unified** *(per-SoC HIDs)*<br>`AppleIsp.sys` (Media Foundation; `AURA8190` / `AURA6037` / `NTAS0090`) | ✅ `AppleIsp.sys`[^fw]<br>Direct `ACPI\AURA8190` (`ISP.asl`, ISP17a + IMX958, in-driver H17 setfile fixup) | 🟡 `AppleIsp.sys`[^fw]<br>Direct `ACPI\AURA6037` (`ISP.asl`, ISP15 + IMX558; driver running, streaming bring-up) | ✅ `AppleIsp.sys`[^fw]<br>Aura `J8MEDCAP`-gated `ACPI\AURA8190` (`J804BoardPkg/ISP.asl`, T8152 + IMX958, Media Foundation) | ❌ Not yet<br>No `AppleIsp` T8103 profile yet | ❌ Not yet |
| **Neural Engine (NPU)** | 🟢 **Unified** *(per-SoC HIDs)*<br>`AppleAne.sys` (MCDM / DXCore; `AURA8145` / `AURA6035` / `AURA815A`) | ✅ `AppleAne.sys`<br>Direct `ACPI\AURA8145` (`ANE.asl`, H17 MCDM/DXCore + SMC Task Manager die temp) | 🟡 `AppleAne.sys`<br>Direct `ACPI\AURA6035` (`ANE.asl`, H15 MCDM driver running) | 🟡 `AppleAne.sys`<br>Aura `J8MEDCAP`-gated `ACPI\AURA815A` (`J804BoardPkg/ANE.asl`, H18 quad Gen3 DART + TLBI HVC + RTKit; IPC handshake WIP) | ❌ Not yet<br>No `AppleAne` H13 profile yet | ❌ Not yet |
| **Video Decode / Encode** | ⚠️ **Divergent** *(non-PnP + backend split)*<br>`AppleAvd.sys` + `AppleAve.sys` (non-PnP WDM via live ADT; `AuroraVideoEncMft`) | 🟡 `AppleAvd.sys` + `AppleAve.sys`<br>Non-PnP WDM + live ADT (`AVD` v5-t2 CM3 FW + v2 DART; `AVE` dual v2 DART + 9003.78 FW + MFT / OBS plugin) | 🟡 `AppleAvd.sys` + `AppleAve.sys`<br>Non-PnP WDM + live ADT (`AVD` v4-t0 CM3 FW + v2 DART; dual-engine `AVE` installed) | ✅ `AppleAvd.sys`[^extfw] / 🟡 `AppleAve.sys`<br>Non-PnP WDM + Aura `J8MEDCAP` / Gen3 DART TLBI HVC (`AVD` direct host Kopsia H.264 NV12 verified under HV; `AVE` 9013.55.1 WIP) | ❌ Not yet<br>No `AppleAvd` / `AppleAve` T8103 profile yet | ❌ Not yet |
| **Sensors, Thermal, Fans & Lid** | 🟢 **Unified**<br>SMC: `AppleSmcGpio.sys` (`NTAS0052`) → `AppleSmcSensors.sys` (`AURA8155`) + `AppleSmcButtons.sys` (`NTAS0054`)<br>AOP: `AppleAopSensors.sys` (`AURA8156`, broker-first) | ✅ `AppleSmcGpio` + `AppleSmcSensors` + `AppleSmcButtons` + `AppleAopSensors`[^fw]<br>SMC hub `NTAS0052` → `AURA8155` (8 WMI thermal zones) + `NTAS0054` (lid `MSLD`); `AURA8156` broker-first AOP sensors (6 WinRT VHF sensors) | ✅ `AppleSmcGpio` + `AppleSmcSensors` + `AppleSmcButtons` + `AppleAopSensors`[^fw]<br>SMC hub `NTAS0052` (dual-fan curves/`AuroraControl`) → `AURA8155` (8 thermal zones) + `NTAS0054` (lid/power); `AURA8156` broker-first AOP sensors (6 WinRT sensors) | ✅ `AppleSmcGpio` + `AppleAopSensors`<br>SMC hub `NTAS0052` (`J804BoardPkg/SMCG.asl`, polled ASCWrap-v8 thermals/fans); `AURA8156` (`J804BoardPkg/SENS.asl`) broker-first over `\Device\AppleAopBroker` (IMU/orientation/lid/temp/Redbird ALS) | ✅ `AppleSmcGpio` + `AppleSmcSensors` + `AppleSmcButtons`<br>SMC hub `NTAS0052` → `AURA8155` (8 WMI thermal zones) + `NTAS0054` (power `bHLD` & lid `MSLD`); no `AppleAopSensors` yet | ❌ Not yet |
| **Battery & Keyboard Backlight** | 🟢 **Unified**<br>`AppleSmcBattery.sys` (`NTAS0053` via SMC hub) + `AppleKbdBacklight.sys` (`NTAS0051`) | ✅ `AppleSmcBattery.sys` + `AppleKbdBacklight.sys`<br>`ACPI\NTAS0053` (`AcpiMediaBatteryPublisher` → `GUID_DEVINTERFACE_APPLE_SMC`, `B0RM`) + `ACPI\NTAS0051` (Dynamic Lighting) | ✅ `AppleSmcBattery.sys` + `AppleKbdBacklight.sys`<br>`ACPI\NTAS0053` (`AcpiMediaBatteryPublisher` → SMC hub) + `ACPI\NTAS0051` (Dynamic Lighting) | ✅ `AppleSmcBattery.sys` + `AppleKbdBacklight.sys`<br>`ACPI\NTAS0053` (`AcpiMediaBatteryPublisher` / `J804BoardPkg/SMCG.asl` → SMC hub, 80% charge limit via `AuroraControl`) + `ACPI\NTAS0051` (`KBL.asl`, Dynamic Lighting) | ✅ `AppleSmcBattery.sys` + `AppleKbdBacklight.sys`<br>`ACPI\NTAS0053` (`AcpiMediaBatteryPublisher` → SMC hub) + `ACPI\NTAS0051` (`KBBL`) | ✅ Inbox ACPI battery (SMC keys via aura, `PNP0C0A` from Mu)<br>🟡 `AppleKbdBacklight` (`ACPI\NTAS0051` from Mu) |
| **CPU Frequency (DVFS) & TSO** | 🟢 **Unified** *(J804 manual PEP pending HW sign-off)*<br>`AppleCpuFreqPep.sys` (`ACPI\AURA8142` / PEP + ADT) + `AppleTso.sys` (`ACTLR_EL1[EnTSO]`) | ✅ `AppleCpuFreqPep.sys` + `AppleTso.sys`<br>Boot-start PEP + live ADT OPP cap (3.05 / 4.46 GHz, SMC fail-stop) + `AppleTso` (`tso-run` Prism unpinning) | ✅ `AppleCpuFreqPep.sys` + `AppleTso.sys`<br>Boot-start PEP + live ADT OPP cap (2.57 / 4.06 GHz, C2 Deep WFI HVC, SMC thermal) + `AppleTso` (`tso-run`) | 🟡 `AppleCpuFreqPep.sys` (`J804BoardPkg/CPUF.asl` + Aura `j804-manual-v1`, pending HW sign-off) + ✅ `AppleTso.sys` (12 cores)<br>Legacy fallback: ✅ ACPI 6.5 `_CPC` CPPC v3 up to 4.79 GHz when `cpufreq=disabled` | ✅ `AppleCpuFreqPep.sys` + `AppleTso.sys`<br>Boot-start PEP + live ADT OPP cap (`T8103` 2.06 / 2.99 GHz + `DESIRED2`) + `AppleTso` | 🟡 aura cluster P-states + load governor<br>No PEP yet |
| **SD Card Reader** | ⚠️ **Divergent** *(PCIe bring-up)*<br>`AppleSdHost.sys` (`PCI\VEN_17A0&DEV_9755`, GL9755 SDPORT miniport) | — (no slot) | 🟡 `AppleSdHost.sys`<br>Native `PNP0A08` PCIe `PCI\17A0:9755` + V2m/AIC MSI (controller & MSI OK with/without HV; card I/O WIP) | ⚠️ 🟡 `AppleSdHost.sys`<br>Aura EL2 synthetic bus-0 ECAM (`0xF90000000`, `SsdtPci0.asl` / `J8MEDCAP`) + Gen3 DART identity map + GSIV 136 (card I/O WIP) | — (no slot) | — (no slot) |
| **USB-C / USB4 & Thunderbolt eGPU** | ⚠️ **Divergent** *(J804 unified pending HW sign-off; J313 xHCI-only)*<br>Target: `AppleTypeC.sys` (`AURA8158`/`6038`) + `AppleUsb4.sys` (`AURA8159`/`6039`) + `AppleUsb4Net.sys` (`ROOT\AURORA_USB4NET`) + inbox `usbxhci.sys` (`PNP0D15`) | ✅ `AppleTypeC` + `AppleUsb4` + `AppleUsb4Net` + `usbxhci`<br>Mu `AuraUsbAcpiPublisher` (`AURA8158`/`AURA8159` + `PNP0D15`; eGPU `dart-apciec` IOMMU + ReBAR + AuroraBios controls) | ✅ `AppleTypeC` + `AppleUsb4` + `AppleUsb4Net` + `usbxhci`<br>Mu `AuraUsbAcpiPublisher` (`AURA6038`/`AURA6039` + `PNP0D15`; T8122 ATCPHY + ACIO v1, 40 Gbps TBIP, eGPU IOMMU/ReBAR, USB2/USB4 split) | 🟡 `AppleTypeC` (`kTypecProfileT8152`) + `AppleUsb4` (`kUsb4ProfileT8152`) + `usbxhci` (`PNP0D15`) via Mu `AuraUsbAcpiPublisher` (`aura,windows-usb-j804-v1`, sparse ports 1/3, pending HW sign-off)<br>Legacy fallback: ✅ carrier `PNP0D10` (`drd1`+`drd3`) | ⚠️ ✅ Inbox `usbxhci.sys` only<br>Direct `ACPI\PNP0D15` (`XHC0`/`XHC1` + Aura/Mu CD3217 S0 VBUS handoff; no `AppleTypeC`/`AppleUsb4`) | 🟡 Inbox `usbxhci` on the left port, USB 2<br>aura resets the eUSB2 repeater |
| **Audio (Speakers / Mic / Jack)** | 🔀 **HW Split**<br>AOP audio: `AppleAopAudio.sys` (`NTAS0081`)<br>MCA/I2S: `AppleMcaAudio.sys` (`NTAS0080`) | ✅ `AppleAopAudio.sys` (`#57` / `#140`)<br>`ACPI\NTAS0081` protected 6-ch speakers (`speakerguardd` v2 supervised DVC) & AOP mic/jack | ❌ Not yet<br>MCA/I2S + AOP mic (`AppleMcaAudio` / `AppleAopAudio` not yet enabled) | ✅ `AppleAopAudio.sys`<br>Aura `J8MEDCAP`-gated `ACPI\NTAS0081` (`J804BoardPkg/AUDIO.asl`, polled AOP RTKit + `dart-sbr`; mics, CS42L84 jack, 6× SN012776 speakers; brokers `AppleAopSensors`) | ✅ `AppleMcaAudio.sys` (`#98`)<br>`ACPI\NTAS0080` TAS5770L stereo speakers with `speakerguardd` v2 kernel lease interlock | ❌ Not yet (AOP-managed) |
| **Touch ID (Biometrics)** | 🟢 **Unified**<br>`AppleMesaBio.sys` + `AppleMesaBioAdapter` (`ACPI\NTAS00B0`, WBF/WBDI + SEP) | 🟡 `AppleMesaBio.sys` (PR `#71` WIP; board-tag handoff `#133` merged)<br>`ACPI\NTAS00B0` enclave enrolment, unlock & native Windows-disk xART WIP | ❌ Not yet<br>`ROOT\AppleMesaBio` WBDI stub only (`MESA_BIO_ENABLE_SEP=0`) | ✅ `AppleMesaBio.sys` + `AppleMesaBioAdapter`[^fw]<br>Aura `J8MEDCAP`-gated `ACPI\NTAS00B0` (`J804BoardPkg/MESA.asl`, SEP post-office alias + SPI2 + `dart-sep` SID 0; WBDI Advanced mode) | ❌ Not yet<br>Not yet enabled | ❌ Not yet |
| **Sleep / Hibernate (S0ix & S4)** | 🟢 **Unified** *(M1–M6 scaffolding; HW DRIPS & PMGR power gating WIP)*<br>`AppleCpuFreqPep` + `AppleSmcButtons` + `aura` (`HV_HVC_AURASLP`) + `mu` | 🟡 Modern Standby S0ix ✅ (`#144`/`#145`/`#153`/`#164`)<br>3/3 S0ix cycles (`slc_off=1`, `99.97%` WFI @ 40 ms, `10.63 W → 3.70 W`, lid/power HID, kbd idle-off); S4 dump requires `"hiber=1"` opt-in; HW DRIPS & PMGR gating WIP | 🟡 Modern Standby S0ix + S4 ✅ (`#144`/`#152`/`#153`/`#164`)<br>3/3 S0ix cycles (`slc_off=1`, `26.46 W → 11.27 W`) + S4 hibernate/resume (`6.2 s`); HW DRIPS & PMGR gating WIP | 🟡 Unified M1–M6 scaffolding merged<br>`T8152` `hv_sleep` descriptor + `AppleCpuFreqPep` wired; pending live J804 HW verification | 🟡 Unified M1–M6 scaffolding merged<br>`T8103` `hv_sleep` descriptor + `AppleCpuFreqPep` wired; pending live J313 HW verification | ❌ Not yet |
| **Secure Boot, Measured Boot & SEP Attestation** | 🟢 **Unified** *(UEFI Secure Boot + SEP attestation; drivers still Test-Signed)*<br>`AppleSepAttest.sys` (`ACPI\AURASEC0`) + `aurora-attest` + `aura`/`mu` | ✅ UEFI Secure Boot + Measured Boot + `AppleSepAttest.sys` (`#162`)<br>`ACPI\AURASEC0` read-only SEP attestation + AuroraBios Secure Boot toggle & CSM lockout; Windows drivers use Test Signing (or custom DB enrollment) | ✅ UEFI Secure Boot + Measured Boot + `AppleSepAttest.sys` (`#162`)<br>`ACPI\AURASEC0` read-only SEP attestation + AuroraBios Secure Boot toggle & CSM lockout; Windows drivers use Test Signing (or custom DB enrollment) | 🟡 Universal `ACPI\AURASEC0` + `aura`/`mu` contract ready; pending live J804 HW verification | 🟡 Universal `ACPI\AURASEC0` + `aura`/`mu` contract ready; pending live J313 HW verification | ❌ Test signing required |

#### Additional working and bring-up targets

| Subsystem | M3 Pro MacBook Pro 14" (`j514s` / `T6030`) | M1 Pro MacBook Pro 16" (`j316s` / `T6000`) | M3 MacBook Air 13" (`j613` / `T8122`) | M5 Pro MacBook Pro (`j714s` / `T6050`) | M2 Pro MacBook Pro (`j414s` / `T6020`) |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Boot & Storage** | ✅ `AppleNvme.sys`<br>Direct `ACPI\NTAS2003` (`AcpiAnsPublisher`, T6030 SART3) | ✅ `AppleNvme.sys`<br>Direct `ACPI\NTAS2003` (T6000 merged in Glass; `mu` PR WIP) | ✅ `AppleNvme.sys`<br>`T8122` support merged (`#154`) | 🟡 `AppleNvme.sys`<br>WinPE / read-only default profile (`targets/j714s/`) | ✅ `AppleNvme.sys`<br>Direct `ACPI\NTAS2003` (T6020 SART3) |
| **Interrupts & SMP** | ✅ `AicHal`<br>CSRT `APPL0008` + AIC3 + T6030 MSI bank (11 cores) | ✅ `AicHal`<br>CSRT `APPL0008` + AIC2 (T6000 merged in Glass) | ✅ `AicHal` / `AppleAic`<br>`T8122` AIC3 support merged (`#154`) | 🟡 `AicHal`<br>Native AIC/FIQ (`targets/j714s/`, 17/18 CPUs) | ✅ `AicHal`<br>CSRT `APPL0008` + AIC2 |
| **Display & GPU** | ✅ `AppleAgxWddm.sys` + internal display<br>G15S (`#126`, D3D12, D3D11, Vulkan/Borealis, OpenGL via Zink) | ✅ `AppleAgxWddm.sys` + `AppleDisplay.sys`<br>`ACPI\NTAS0024`/`NTAS0070` G13S + 120 Hz ProMotion DCP + HW cursors merged in Glass (`aura`/`mu`/`mesa` PRs WIP) | 🟡 Inbox `BasicDisplay`<br>Bring-up (`#154`) | 🟡 Inbox `BasicDisplay`<br>iBoot framebuffer (no DCP driver) | 🟡 `AppleDisplay.sys` + `AppleAgxWddm.sys`<br>`ACPI\NTAS0070` / `NTAS0024` G14S WDDM bring-up |
| **Input & Audio** | ✅ `AppleMtpHid.sys` (`ACPI\NTAS0050`)<br>✅ `AppleMcaAudio.sys` (`#127`, speakers & mic) | 🟡 `AppleSpi3Diag.sys` (`ACPI\NTAS0001`, unified T6000 SPI3)<br>🟡 Audio PR `#114` WIP | ✅ `AppleMtpHid.sys` (WinPE mouse) + `AppleSmcGpio` MTP reset pin (`#154`)<br>❌ Audio not yet enabled | ✅ `AppleMtpHid.sys` (`ACPI\NTAS0050`, M5 profile)<br>❌ Audio not yet enabled | ✅ `AppleMtpHid.sys` (`NTAS0050`) / `AppleSpiHid`<br>🟡 `AppleMcaAudio.sys` (`NTAS0080`) + `AppleAopAudio.sys` (`NTAS0081`) capture |
| **USB / Networking / SD** | ✅ `AppleTypeC.sys` (`AURA6038`) + `usbxhci.sys` + `AppleBcmWifi` / `AppleBcmBluetooth` (`14E4:4434`/`5F72`) + ✅ `AppleSdHost.sys` GL9755 (`#131`, 50 MHz ADMA2 + hotplug MSI) | 🟡 `AppleBcmWifi.sys` (`PCI\14E4:4433` BCM4387 in `Glass#77`/`#115` WIP) | 🟡 Bring-up WIP | 🟡 USB installer + Realtek USB Ethernet; `AppleCentauri*` N1 drivers built | 🟡 `usbxhci.sys` (`PNP0D15`) + USB4; `AppleBcm*` Wi-Fi/BT WIP; `AppleSdHost.sys` (`17A0:9755`) |
| **Power & SMC** | ✅ `AppleSmcGpio` (`NTAS0052`) → `AppleSmcBattery` (`NTAS0053`), `AppleSmcButtons` (`NTAS0054`), `AppleSmcSensors` (`AURA8155`), `AppleKbdBacklight` (`NTAS0051`), `AppleAopSensors` (`AURA8156`), `AppleCpuFreqPep` (T6030), `AppleTso` | ✅ `AppleCpuFreqPep.sys` (T6000 PEP merged in Glass) | ✅ `AppleSmcGpio` (`#154`) | 🟡 `targets/j714s/` local SMC / Battery / CpuFreq profiles built | ✅ `AppleSmcGpio` (`NTAS0052`) → `AppleSmcBattery`, `AppleSmcButtons`, `AppleKbdBacklight`, `AppleLidAngle` (`NTAS0082`) |

Upstream keeps this matrix, with each driver's bring-up mechanism and the gaps left to close, in [docs/driver-unification.md](https://github.com/aurora-silicon/Glass/blob/unified-windows/docs/driver-unification.md). It now has an M4 family column (MacBook Air 13″, Mac mini, 16″ MacBook Pro), all 🟡 until an M4 starts it.

[^fw]: Requires per-machine vendor firmware extracted from macOS via [`aurora-installer`](https://github.com/aurora-silicon/aurora-installer) and staged on Windows via [`tools/stage-aurora-vendorfw.ps1`](https://github.com/aurora-silicon/Glass/blob/unified-windows/tools/stage-aurora-vendorfw.ps1) into `C:\Windows\System32\drivers\aurora-firmware\`.
[^extfw]: Requires user-extracted macOS firmware staged outside source control (Broadcom wireless under `C:\NTASI\wireless\manifest.json`, MTP trackpad `tpmtfw.bin` via `FirmwarePath`, or T8152 AVD tunable blob `\SystemRoot\System32\drivers\apple-avd-t8152.bin`).

</details>

<details>
<summary><strong>Firmware</strong></summary>

No proprietary Apple firmware, calibration blobs, Apple compiler outputs, or
Microsoft WDK/Windows binaries are distributed in this repository.
[`aurora-installer`](https://github.com/aurora-silicon/aurora-installer)
extracts per-model and per-machine firmware onto `ESP:\vendorfw\firmware.tar`
and `ESP:\vendorfw\manifest.txt` during installation. On Windows 11, run
[`tools/stage-aurora-vendorfw.ps1`](tools/stage-aurora-vendorfw.ps1) as
Administrator to verify SHA-256 digests and stage the tree atomically into
`C:\Windows\System32\drivers\aurora-firmware\`:

```powershell
powershell -ExecutionPolicy Bypass -File tools\stage-aurora-vendorfw.ps1
```

#### Drivers Consuming `aurora-firmware\` Automatically

| Hardware | Driver | Staged Path under `C:\Windows\System32\drivers\aurora-firmware\` |
| :--- | :--- | :--- |
| J813 & J804 FaceTime HD Camera | `AppleIsp` | `apple\isp_2224_01XX.dat` (raw IMX958 setfile; H17 fixup runs in-driver on J813, raw load on J804) |
| J516c FaceTime HD Camera | `AppleIsp` | `apple\isp_1921_01XX.dat` (raw macOS IMX558 setfile) |
| J813, J516c & J804 Ambient Light Sensor | `AppleAopSensors` | `apple\aop-als-cal.bin` / `apple\j804-aop-als-cal.bin` (per-machine VD6286 `CalibrationData`) |
| J813 & J804 N1 Wi-Fi / Bluetooth | `AppleCentauriBus` | `apple\centauri\<board>-ftab.bin` (pass `-ProvisionCentauriHash` to bind `FirmwareSha256`) |
| J804 Touch ID (Mesa V3) | `AppleMesaBio` | `apple\mesacal-j804.bin` & `apple\msrk-j804.bin` (per-machine sensor calibration & root key) |
| Neural Engine Harness | `ane-test.exe` | Pass `--fixture-dir <dir>` with your own compiled `.hwx` + aux sections |

#### Drivers Using Separate User-Staged Firmware Paths

| Hardware | Driver | Expected Runtime Staging |
| :--- | :--- | :--- |
| Broadcom Jura Wi-Fi / Bluetooth (`j516c`, `j414s`) | `AppleBcmWifi` / `AppleBcmBluetooth` | `C:\NTASI\wireless\manifest.json` (or `FirmwarePackagePath` registry value) |
| MTP Keyboard & Trackpad (`j813`, `j516c`, `j714s`, `j414s`) | `AppleMtpHid` | User-extracted `tpmtfw.bin` (via device `FirmwarePath`) |

See [`LICENSES.md`](LICENSES.md) for the full firmware and provenance policy.

</details>

<details>
<summary><strong>Build and test</strong></summary>

#### 1. Prerequisites

- **Portable host tests (Linux or macOS):** `cc` / `clang` (with ASan/UBSan), `python3` (`>= 3.10`), and `git`.
- **ARM64 Windows driver cross-build (macOS):** Homebrew `llvm` (`clang-cl`, `llvm-readobj`, `llvm-objdump`) + `lld` (`lld-link`), `zsh`, `osslsigncode` (for test-signing), and Microsoft **WDK + Windows SDK `10.0.26100.6584`** NuGet packages extracted locally (`Include/10.0.26100.0/` and `Lib/10.0.26100.0/km/ARM64/`).
- **Optional companion apps:** `.NET 10 SDK` for `apps/AuroraFanControl`.

#### 2. Run Portable Host Tests (No WDK or Mac Hardware Required)

```sh
# Kernel safety lint (HVCI / NX-pool & legacy-API bans)
python3 tests/check-kernel-safety.py

# Full platform host test suite (47 driver test suites with ASan/UBSan)
tools/driver list
tools/driver test all

# Or run individual driver gates directly
drivers/AppleAgxWddm/tests/run-host-tests.sh
drivers/AppleDisplay/tests/run-host-tests.sh
drivers/AppleIsp/tests/run-host-tests.sh
```

#### 3. Cross-Build ARM64 Windows Drivers on macOS

Pass `WDK_ROOT`, `SDK_ROOT`, and `SDK_LIB_ROOT` directly (or set
`AURORA_ASAHI_WORKSPACE` if using the `build/deps/*-26100.6584/package/c`
workspace layout):

```sh
WDK_ROOT=/path/to/wdk-arm64-26100.6584/package/c \
SDK_ROOT=/path/to/windows-sdk-cpp-26100.6584/package/c \
SDK_LIB_ROOT=/path/to/windows-sdk-cpp-arm64-26100.6584/package/c \
OUT_DIR=/path/to/out \
  drivers/AppleAgxWddm/build-macos.sh
```

To install built drivers on a Windows 11 ARM64 test machine, enable Test Signing
(`bcdedit /set testsigning on`), trust your local test signing certificate in
`LocalMachine\Root` and `LocalMachine\TrustedPublisher`, and install packages
with `pnputil /add-driver <driver>.inf /install`.

</details>

<details>
<summary><strong>Repository layout</strong></summary>

| Path | Purpose |
| :--- | :--- |
| [`drivers/`](drivers/) | 60 Windows ARM64 kernel drivers, `AicHal`, and portable C11 hardware cores (`core/` & `tests/`) |
| [`common/`](common/) | Shared cross-driver portable libraries (for example `common/adt/` Apple Device Tree walker) |
| [`include/`](include/) | Shared public IOCTL and cross-driver ABI headers (`AppleMtpHidIoctl.h`, `AppleCpuFreqPepIoctl.h`, `AppleTsoIoctl.h`) |
| [`umd/`](umd/) | **Borealis** D3D11 UMD (`AuroraD3D11Triton` + vendored MIT Triton frontend) and UMD build scripts |
| [`gpu/`](gpu/) | **Borealis** GPU build overlays/patches (`honeykrisp-port`, `dxvk-port`, `vkd3d-port`, `vulkan-loader-port`), probes (`vkprobe`, `vktests`, `dxil-corpus`) |
| [`apps/`](apps/) | Windows companion utilities (`AuroraControl` [Force Touch trackpad & haptics, backlight, SMC thermals/fans/charge limit, CPU DVFS], `AuroraFanControl` [.NET 10], `AuroraFurMarkVK`) |
| [`auroradbg/`](auroradbg/) | `abg` build, boot, recovery, and guest-control CLI/service |
| [`targets/`](targets/) | Per-machine manifests and target profiles (`j414s`, `j714s`, `j715`, `j804`; `j813`/`j516c` boot/ACPI profiles live in `aura`/`mu` on `unified-windows`) |
| [`integration/`](integration/) | Host/hardware integration and differential test harnesses |
| [`tests/`](tests/) | Repository-level host contracts, platform test runner (`run-platform-host-tests.sh`), and `check-kernel-safety.py` |
| [`tools/`](tools/) | Unified driver CLI (`tools/driver`), signing, packaging, firmware staging, and telemetry decoders |
| [`docs/`](docs/) | Architecture notes and subsystem documentation |
| [`LICENSES/`](LICENSES/) | Full license texts (`MIT.txt`, `GPL-2.0-only.txt`, `Apache-2.0.txt`) |

</details>

<details>
<summary><strong>Contributing</strong></summary>

**Pull requests are welcome!** Target **`unified-windows`** on `Glass` (and
`unified-windows` on `aura`, `mu`, and `mesa` when submitting cross-repo
changes).

#### High-Impact Areas Looking for Contributors

| Area | Entry Points | Hardware / WDK Needed? |
| :--- | :--- | :--- |
| **Audio (Speakers & Microphones)** | [`drivers/AppleMcaAudio/`](drivers/AppleMcaAudio/), [`drivers/AppleAopAudio/`](drivers/AppleAopAudio/) | Working on `j804` (`AppleAopAudio` T8152); bring-up on `j813` / `j516c` (T6020 cores in-tree) |
| **USB-C / USB4 Hot-Plug & DP Alt-Mode** | [`drivers/AppleTypeC/`](drivers/AppleTypeC/), [`drivers/AppleUsb4/`](drivers/AppleUsb4/) | Portable cores testable on host; hardware bring-up on `j516c` / `j813` |
| **Hardware Video Decode / Encode MFT** | [`drivers/AppleAvd/`](drivers/AppleAvd/), [`drivers/AppleAve/`](drivers/AppleAve/) | Media Foundation transform & DXVA wiring on `j813` / `j516c` |
| **Sleep / Hibernate (Modern Standby)** | `AppleCpuFreqPep`, `AuroraPlatformPower`, `aura` / `mu` | Power-state transitions across EL2, ACPI, and KMDs |
| **New Mac Model Profiles** | [`targets/`](targets/), `mu` `unified-windows`, `aura` `unified-windows` | Sibling SoC models (`j815`, `j514c`/`j514m`, `j714s`, `j804`, M1/M4) |
| **Portable Core Hardening & Host Tests** | `drivers/*/tests/run-host-tests.sh`, `tests/` | **No Mac or WDK required** — runs on any Linux/macOS host |

#### Before Opening a Pull Request

1. Read [`CONTRIBUTING.md`](CONTRIBUTING.md) and ensure every new source file carries `SPDX-License-Identifier: MIT` (no proprietary Apple binaries, macOS symbols, personal paths, or leaked code).
2. Run `python3 tests/check-kernel-safety.py` and `tools/driver test all` (or your affected driver's `tests/run-host-tests.sh`).
3. Include **`Tested:`** and **`Risk: two-way`** (or **`Risk: one-way`**) lines in your PR description.

</details>

## Security, licensing and trademarks

- **Security:** Report kernel-driver or firmware-parsing vulnerabilities privately via GitHub Security Advisories — see [`SECURITY.md`](SECURITY.md).
- **Licensing:** All Glass drivers (including Borealis GPU drivers) and original contributions are licensed under the **MIT License** (with select files dual-licensed `GPL-2.0-only OR MIT` or `BSD-2-Clause-Patent OR MIT`, usable under MIT, and Apache-2.0 for `auroradbg/native/vdm`). Per-file `SPDX-License-Identifier` headers and [`LICENSE`](LICENSE) / [`LICENSES.md`](LICENSES.md) govern each file.
- **Provenance:** Acceptable inputs include Asahi/Aurora Linux sources, upstream `aura`/Mu/Mesa work, public Arm/ACPI/UEFI/HID/WDK documentation, and hardware traces from project-owned Macs. Leaked source, private Apple documentation, internal binaries, and proprietary blobs are never accepted.
- **Project Relationship & Trademarks:** Glass & Borealis Drivers (Aurora Silicon) are independent experimental work, not an official Asahi Linux or NT-for-ASi product, and are not affiliated with, endorsed by, or sponsored by Apple Inc. or Microsoft Corporation. Apple, Mac, MacBook Air, MacBook Pro, Apple Silicon, ProMotion, and FaceTime are trademarks of Apple Inc. Windows, Direct3D, and DirectX are trademarks of Microsoft Corporation.

Thanks to Asahi Linux, NT-for-ASi, Aura, Project Mu, TianoCore, Mesa, and all contributors testing hardware, traces, and reviews.
