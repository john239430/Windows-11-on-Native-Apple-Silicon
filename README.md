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
> The tables show upstream as of December 24, 2026: sleep (Modern Standby) on the MacBook Air (M5) and the 16″
> MacBook Pro (M3 Max), external displays over USB‑C, Secure Boot with SEP attestation, the 14″ MacBook Pro (M3 Pro).
> This fork's code last synced on December 9; the December 24 sync is being tested.
>
> What Aurora Silicon has for the M4 now (December 24, 2026): [targets/j715/upstream-2026-12-24.md](targets/j715/upstream-2026-12-24.md).

> [!WARNING]
> Experimental. Windows needs test signing (`bcdedit /set testsigning on`) and can
> crash, lose data, or need recovery. Use a spare Windows installation and keep backups.

## Which Macs work

● Works  ◐ Partly works  ○ Not yet  — Not available on this Mac

| | MacBook Air<br>13″ M5 | MacBook Pro<br>16″ M3 Max | MacBook Pro<br>14″ M6 | MacBook Air<br>15″ M4 | MacBook Pro<br>14″ M5 Pro | MacBook Pro<br>14″ M2 Pro |
| :--- | :-: | :-: | :-: | :-: | :-: | :-: |
| Starts from the internal SSD | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | [●](targets/j715/windows/README.md) | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) |
| All CPU cores | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AicHal) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AicHal) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | [●](targets/j715/windows/README.md) | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AicHal) |
| Hyper‑V and WSL2 | [●](https://github.com/aurora-silicon/aura/tree/unified-windows) | [●](https://github.com/aurora-silicon/aura/tree/unified-windows) | [●](https://github.com/aurora-silicon/aura/tree/unified-windows) | ○ | ○ | ○ |
| Graphics: DirectX 12, DirectX 11, Vulkan | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | ◐ | ○ | ◐ |
| Built-in display | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | ◐ | ◐ | ◐ |
| Keyboard and trackpad | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/drivers/m6input) | [●](targets/j715/windows/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) |
| Touch ID | ○ | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMesaBio) | ○ | ○ | ○ |
| Wi‑Fi | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriWifi) | [●](https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/releases/download/j715-drivers-2026.12.07/bcm4388wcx-j715-1.0.0.22.zip) | ○ | ◐ |
| Bluetooth | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriBluetooth) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmBluetooth) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriBluetooth) | [●](https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/releases/download/j715-drivers-2026.12.07/bcm4388bt-j715-1.0.0.6.zip) | ○ | ◐ |
| FaceTime HD camera | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleIsp) | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleIsp) | ○ | ○ | ○ |
| Neural Engine | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAne) | ◐ | ◐ | ○ | ○ | ○ |
| Video encode and decode | ◐ | ◐ | ◐ | ○ | ○ | ○ |
| Battery | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ◐ | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) |
| Keyboard backlight | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleKbdBacklight) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleKbdBacklight) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleKbdBacklight) | [◐](targets/j715/README.md) | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleKbdBacklight) |
| Sensors, fans and lid | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcSensors) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcSensors) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcGpio) | ○ | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmc) |
| CPU speed control | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCpuFreqPep) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCpuFreqPep) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCpuFreqPep) | ◐ | ◐ | ○ |
| USB‑C | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleTypeC) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleTypeC) | ◐ | ◐ | ◐ | ◐ |
| Thunderbolt and USB4 | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleUsb4) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleUsb4) | ◐ | ○ | ○ | ◐ |
| SD card slot | — | ◐ | ◐ | — | ○ | ◐ |
| Speakers and microphones | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAopAudio) | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAopAudio) | ○ | ○ | ○ |
| Sleep | ◐ | ◐ | ○ | ○ | ○ | ○ |
| Starts without test signing | ○ | ○ | ○ | ○ | ○ | ○ |

Click a ● to get that driver. On the MacBook Air 15″ (M4), Wi‑Fi and Bluetooth are downloads
and its other ● need no Windows driver; it needs the M4 boot stack ([targets/j715](targets/j715/README.md);
source in this fork's [aura](https://github.com/john239430/aura/tree/m4-windows) and [mu](https://github.com/john239430/mu/tree/m4-windows)). On the other Macs, a ● opens the driver's source in upstream
Glass.

Have another Mac with M4? The MacBook Air 13″, MacBook Pro 14″, iMac and Mac mini are ready to test:
[help test](targets/m4/README.md).

## Every Mac with Apple silicon

<details>
<summary><strong>MacBook Neo</strong> · 1 model</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| MacBook Neo (A18 Pro) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |

</details>

<details>
<summary><strong>MacBook Air</strong> · 9 models</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| MacBook Air (M1, 2020) | In progress · upstream Glass | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleNvme) | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAgxWddm) | [◐](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleDisplay) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSpi3Diag) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleBcmWifi) | ○ | ○ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMcaAudio) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ○ |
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
<summary><strong>MacBook Pro</strong> · 28 models</summary>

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
| MacBook Pro 14″ (M5 Pro) | In progress | ◐ | ○ | ◐ | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleMtpHid) | ○ | ○ | ○ | ○ | ◐ | ○ |
| MacBook Pro 14″ (M5 Max) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M5 Pro) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 16″ (M5 Max) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  |  |  |
| MacBook Pro 14″ (M6) | Works | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/README.md) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/targets/j804/windows/drivers/m6input) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriWifi) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleCentauriBluetooth) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleIsp) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleAopAudio) | [●](https://github.com/aurora-silicon/Glass/tree/unified-windows/drivers/AppleSmcBattery) | ○ |

</details>

<details>
<summary><strong>Mac mini</strong> · 5 models</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| Mac mini (M1, 2020) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac mini (M2, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac mini (M2 Pro, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac mini (M4, 2024) | Ready to test · [help test](targets/m4/README.md) |  |  |  |  |  |  |  |  | — |  |
| Mac mini (M4 Pro, 2024) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |

</details>

<details>
<summary><strong>iMac</strong> · 6 models</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| iMac 24″ (M1, two ports, 2021) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M1, four ports, 2021) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M3, two ports, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M3, four ports, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M4, two ports, 2024) | Ready to test · [help test](targets/m4/README.md) |  |  |  |  |  |  |  |  | — |  |
| iMac 24″ (M4, four ports, 2024) | Ready to test · [help test](targets/m4/README.md) |  |  |  |  |  |  |  |  | — |  |

</details>

<details>
<summary><strong>Mac Studio</strong> · 6 models</summary>

| Mac | Windows 11 | SSD | Graphics | Display | Keyboard and trackpad | Wi‑Fi | Bluetooth | Camera | Speakers and mics | Battery | Sleep |
| :--- | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| Mac Studio (M1 Max, 2022) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M1 Ultra, 2022) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M2 Max, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M2 Ultra, 2023) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M4 Max, 2025) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |
| Mac Studio (M3 Ultra, 2025) | <img src="docs/badges/not-tested.png" alt="Not tested yet" height="44"> |  |  |  |  |  |  |  |  | — |  |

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

| Mac Model | Board | SoC / GPU | Boot Stack | Current State |
| :--- | :--- | :--- | :--- | :--- |
| **MacBook Air 13" (M5)** | `j813` | `T8142` / G17G | [`aura`](https://github.com/aurora-silicon/aura/tree/unified-windows) + [`mu`](https://github.com/aurora-silicon/mu/tree/unified-windows) | **Primary target** — native D3D12/D3D11/Vulkan GPU desktop, Hyper-V/WSL2 (`FEAT_NV2`), NVMe, Force Touch haptic trackpad + palm rejection, N1 Wi-Fi/BT, Camera, NPU, Sensors |
| **MacBook Pro 16" (M3 Max)** | `j516c` | `T6031` / G15C | [`aura`](https://github.com/aurora-silicon/aura/tree/unified-windows) + [`mu`](https://github.com/aurora-silicon/mu/tree/unified-windows) | **Primary target** — 120 Hz ProMotion HDR native D3D12/D3D11/Vulkan desktop, Hyper-V/WSL2 (`FEAT_NV2` + GICv2m PCIe MSI), NVMe, Force Touch haptic trackpad + palm rejection, Jura Wi-Fi/BT, Sensors/Fans |
| **MacBook Pro 14" (M6)** | `j804` | `T8152` / G18G | [`aura`](https://github.com/aurora-silicon/aura/tree/unified-windows) carrier + [`mu`](https://github.com/aurora-silicon/mu/tree/unified-windows) | **Carrier-hosted desktop** ([`targets/j804/`](targets/j804/windows/README.md)) — 120 Hz VRR/HDR10 GPU desktop, Hyper-V/WSL2 (`FEAT_NV2`), NVMe AHCI, dual USB-C (`drd1`+`drd3`), CPPC v3 DVFS + TSO, N1 Wi-Fi/BT, Camera, Audio (mics/jack/speakers), AOP Sensors (IMU/Lid/Orientation/Temp/Redbird ALS), Touch ID (SEP + WBDI), SDXC (`AppleSdHost`), AVE/ANE bring-up, Win11 Haptic Precision Touchpad + Force Touch + palm rejection/DWT, SMC/Fan/Backlight |
| **MacBook Pro 14" (M5 Pro)** | `j714s` | `T6050` | Aura / SPTM + [`mu`](https://github.com/aurora-silicon/mu/tree/unified-windows) | **Bring-up profile** ([`targets/j714s/`](targets/j714s/windows/README.md)) |
| **MacBook Pro 14" (M2 Pro)** | `j414s` | `T6020` / G14S | [`aura`](https://github.com/aurora-silicon/aura/tree/unified-windows) + [`mu`](https://github.com/aurora-silicon/mu/tree/unified-windows) | **Reference target** ([`targets/j414s/`](targets/j414s/)) |
| **MacBook Air 15" (M4)** *(this fork)* | `j715` | `T8132` / G16G | [`aura`](https://github.com/john239430/aura/tree/m4-windows) + [`mu`](https://github.com/john239430/mu/tree/m4-windows) (`m4-windows`) | **Bring-up** ([`targets/j715/`](targets/j715/README.md)) — Windows on the internal SSD (first start with no Mac attached, 2026-12-07), Wi-Fi/BT, keyboard + Precision Touchpad, Vulkan/OpenGL on the GPU with 32 GB of unified memory reported, DWM on the M4 with Direct3D 10.1, Vulkan 1.4 and OpenGL 4.6 (companion drivers); `AppleAgxWddm` G16G: boot probe ran on the Air (2026-12-11), WDDM 2 render-only start + compute job backend built |
| **MacBook Air 13", MacBook Pro 14", iMac, Mac mini (M4)** *(this fork)* | `j713` `j604` `j623` `j624` `j773g` | `T8132` / G16G | [`aura`](https://github.com/john239430/aura/tree/m4-windows) + [`mu`](https://github.com/john239430/mu/tree/m4-windows) (`m4-windows`) | **Test builds** ([`targets/m4/`](targets/m4/README.md)) — the J715's stack with each Mac's board, trackpad and Wi-Fi module; untested |

> [!NOTE]
> Sibling Macs on the same SoC (for example M5 Air 15" `j815`, M5 Pro/Max
> variants, or M3 Max 14" `j514c`/`j514m`) share silicon foundations but are
> **untested** unless explicitly listed above. M1 and A18 Pro Macs are not yet
> supported as tested Windows boot targets; the M4 MacBook Air 15" (`j715`) is
> in bring-up in this fork, and the other M4 Macs have test builds.

**Legend:** `✅` Working (hardware-verified on Windows 11 ARM64) · `🟡` Partial / in bring-up · `❌` Not yet supported · `—` Not applicable

| Subsystem | M5 MacBook Air (`j813`) | M3 Max MacBook Pro (`j516c`) | M6 MacBook Pro (`j804`) |
| :--- | :--- | :--- | :--- |
| **Windows 11 Boot & Internal NVMe** | ✅ `AppleNvme` (SART3, QD=64 async) | ✅ `AppleNvme` (T6031 ANS2 async) | ✅ Carrier AHCI (NVMe partition or RAM) |
| **CPU / SMP & Interrupts** | ✅ `AicHal` + AIC3 + Aura EL2 (10 cores); emulated GICv3 when Hyper-V is enabled | ✅ `AicHal` + AIC3 + Aura EL2 (16 cores); emulated GICv3 + GICv2m PCIe MSI when Hyper-V is enabled | ✅ Carrier vGIC (12 cores) |
| **Virtualization (Hyper-V / WSL2)** | ✅ `FEAT_NV2` + emulated GICv3 (`HypervisorPresent=True`, AuroraBios toggle) | ✅ `FEAT_NV2` + emulated GICv3 + GICv2m PCIe MSI (`HypervisorPresent=True` with Wi-Fi/BT/SDXC, AuroraBios toggle) | ✅ `FEAT_NV2` + emulated GICv3 + GICv2m (`HypervisorPresent=True`, 4 KiB Shadow Stage-2, 12 cores + 120 Hz GPU) |
| **Display & Scanout** | ✅ Unified DCP + HW cursor (60 Hz) | ✅ Unified DCP 27.2 + IRQ + HW cursor (120 Hz ProMotion HDR) | ✅ Carrier DCP scanout (120 Hz VRR / HDR10) |
| **3D GPU (D3D12 / D3D11 / Vulkan / DWM)** | ✅ `AppleAgxWddm` G17G + Mesa (Native D3D12 ARM64X, D3D11, Vulkan 1.4, UWP AppContainer) | ✅ `AppleAgxWddm` G15C + Mesa (Native D3D12 ARM64X, D3D11, Vulkan 1.4, UWP AppContainer, 1380 MHz DVFS) | ✅ G18G GPU DWM + Mesa (D3D12, D3D11, Vulkan 1.4) |
| **Keyboard, Trackpad & Force Touch Haptics** | ✅ `AppleMtpHid` (keyboard, Win11 Haptic Precision Touchpad, Taptic Engine Force Touch, palm rejection + DWT, `AuroraControl` UI)[^extfw] | ✅ `AppleMtpHid` (keyboard, Win11 Haptic Precision Touchpad, Taptic Engine Force Touch, palm rejection + DWT, `AuroraControl` UI)[^extfw] | ✅ `m6input` (keyboard, Win11 Haptic Precision Touchpad, Taptic Engine Force Touch, palm rejection + DWT, `AuroraControl` UI) |
| **Wi-Fi** | ✅ `AppleCentauriWifi` (Apple N1, WiFiCx)[^fw] | ✅ `AppleBcmWifi` (Broadcom Jura, WiFiCx — works with and without Hyper-V)[^extfw] | ✅ `AppleCentauriWifi` (Apple N1, WiFiCx)[^fw] |
| **Bluetooth** | ✅ `AppleCentauriBluetooth` (N1 HCI + LE)[^fw] | ✅ `AppleBcmBluetooth` (Jura HCI — works with and without Hyper-V)[^extfw] | ✅ `AppleCentauriBluetooth` (N1 HCI + LE)[^fw] |
| **Camera (FaceTime HD)** | ✅ `AppleIsp` (ISP17a + IMX958, Media Foundation)[^fw] | 🟡 `AppleIsp` (ISP15 + IMX558, `AURA6037` bring-up)[^fw] | ✅ `AppleIsp` (T8152 + IMX958, Media Foundation)[^fw] |
| **Neural Engine (NPU)** | ✅ `AppleAne` (H17 MCDM / DXCore NPU) | 🟡 `AppleAne` (H15 MCDM driver running) | 🟡 `AppleAne` (H18 MCDM / DXCore NPU enumerated on `AURA815A`, quad Gen3 DART + TLBI HVC & post-office RTKit ready; H18 IPC handshake WIP) |
| **Video Decode / Encode** | 🟡 `AppleAvd` (v5-t2) / `AppleAve` + MFT (`AuroraVideoEncMft`) & OBS plugin | 🟡 `AppleAvd` (v4-t0) / dual-engine `AppleAve` drivers installed | ✅ `AppleAvd` (Kopsia direct host, Gen3 `dart-avd` + TLBI HVC, PSD `#50` — bit-exact hardware H.264 NV12 decode & reset verified under Hyper-V)[^extfw] / 🟡 `AppleAve` (`AppleAVE2FW-9013.55.1` boot/session open; 9013 frame layout WIP) |
| **Sensors, Thermal & Lid** | ✅ `AppleSmcSensors` (8 WMI thermal zones), `AppleAopSensors` (6 WinRT HID sensors)[^fw], Lid (`MSLD`) | ✅ `AppleSmcSensors` (8 WMI thermal zones, fans, Lid `MSLD`, power button), `AppleAopSensors` (6 WinRT HID sensors)[^fw] | ✅ `AppleSmcGpio` (SMC thermal keys, live fan control via `AuroraControl`), `AppleAopSensors` (brokered over `AppleAopAudio`: live 6-axis IMU, fused orientation, lid hinge angle, board temp & `Redbird` ALS via WinRT HID Sensor Collection V2) |
| **Battery & Keyboard Backlight** | ✅ `AppleSmcBattery` + `AppleKbdBacklight` | ✅ `AppleSmcBattery` + `AppleKbdBacklight` | ✅ `AppleSmcBattery` (80% charge limit via `AuroraControl`) + `AppleKbdBacklight` |
| **CPU Frequency (DVFS) & TSO** | ✅ `AppleCpuFreqPep` (3.05 / 4.46 GHz + thermal ladder) + `AppleTso` | ✅ `AppleCpuFreqPep` (2.57 / 4.06 GHz + C2 Deep WFI) + `AppleTso` | ✅ ACPI 6.5 CPPC v3 DVFS (up to 4.79 GHz via Aura/Mu), `AppleCpuFreqPep` T8152 profile + `AppleTso` (hardware TSO active on all 12 cores) |
| **SD Card Reader** | — (no slot) | 🟡 `AppleSdHost` (GL9755 SDPORT miniport — PCIe controller & MSI OK with and without Hyper-V; card I/O WIP) | 🟡 `AppleSdHost` (GL9755 SDPORT miniport on `apcie2` — PCIe controller, Gen3 DART identity map/DMA & GSIV 136 OK; card media I/O WIP) |
| **USB-C / USB4** | 🟡 `AppleTypeC` / `AppleUsb4` bring-up (host CDC serial active) | 🟡 `AppleTypeC` (T8122 ATCPHY + dual SPMI) + `AppleUsb4` (ACIO v1) running | ✅ Dual carrier USB-C xHCI hosts (`drd1` + `drd3` / `XHC1` + `XHC2`, both live on `usbxhci.inf`) |
| **Audio (Speakers / Mic / Jack)** | ❌ Not yet (`AppleMcaAudio` / `AppleAopAudio` T6020 WIP) | ❌ Not yet | ✅ `AppleAopAudio` (T8152 internal mics, CS42L84 3.5mm jack, protected 6× SN012776 speakers) |
| **Touch ID (Biometrics)** | ❌ Not yet (`AppleMesaBio` WBDI stub only) | ❌ Not yet (`AppleMesaBio` WBDI stub only) | ✅ `AppleMesaBio` + `AppleMesaBioAdapter` (T8152 SEP + Mesa V3, WBDI Advanced mode, `WbioSrvc` unit)[^fw] |
| **Sleep / Hibernate** | ❌ Not yet | ❌ Not yet | ❌ Not yet |
| **Secure Boot (Non-Test-Signed)** | ❌ Test Signing required | ❌ Test Signing required | ❌ Test Signing required |

[^fw]: Requires per-machine vendor firmware extracted from your own macOS installation by [`aurora-installer`](https://github.com/aurora-silicon/aurora-installer) and staged on Windows via [`tools/stage-aurora-vendorfw.ps1`](tools/stage-aurora-vendorfw.ps1) into `C:\Windows\System32\drivers\aurora-firmware\`.
[^extfw]: Requires user-extracted macOS firmware staged outside source control (Broadcom wireless under `C:\NTASI\wireless\manifest.json`, MTP trackpad `tpmtfw.bin` via `FirmwarePath`).

#### Reference &amp; Bring-up Targets (M5 Pro <code>j714s</code> &amp; M2 Pro <code>j414s</code>)

| Subsystem | M5 Pro MacBook Pro (`j714s` / `T6050`) | M2 Pro MacBook Pro (`j414s` / `T6020`) |
| :--- | :--- | :--- |
| **Boot & Storage** | 🟡 WinPE / read-only `AppleNvme` default | ✅ Internal NVMe (`AppleNvme`) |
| **Interrupts & SMP** | 🟡 Native AIC/FIQ (17/18 CPUs) | ✅ `AicHal` + AIC2 |
| **Display & GPU** | 🟡 iBoot framebuffer (no DCP driver) | 🟡 `AppleDisplay` + G14S WDDM bring-up |
| **Input** | ✅ `AppleMtpHid` (M5 profile) | ✅ `AppleMtpHid` / `AppleSpiHid` |
| **USB / Networking** | 🟡 USB installer + Realtek USB Ethernet; N1 drivers built | 🟡 Left/right xHCI + USB4; Broadcom Wi-Fi/BT WIP; `AppleSdHost` GL9755 |
| **Power & SMC** | 🟡 SMC / Battery / PEP profile built | ✅ `AppleSmcBattery`, `AppleKbdBacklight`, SMC/Lid |

See [`targets/j714s/windows/README.md`](targets/j714s/windows/README.md) and [`targets/j414s/`](targets/j414s/) for profile-specific details.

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
