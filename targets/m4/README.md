# Windows on other M4 Macs: help test

Windows 11 runs on the MacBook Air 15″ (M4) in this fork ([targets/j715](../j715/README.md)). The other
Macs with the M4 chip use the same chip, so most of that work carries over. Before anyone can say a
Mac works, someone who owns it has to try it. This page is for you if you have one.
What Aurora Silicon's projects have for the M4 as of December 24, 2026: [targets/j715/upstream-2026-12-24.md](../j715/upstream-2026-12-24.md).
On December 25, upstream Glass merged its own M4 bring-up for the MacBook Air 13″, Mac mini and 16″ MacBook Pro
(M4 Pro and Max), built and tested on a computer but not yet started on an M4. Its GPU profile is for a different
GPU firmware than these Macs ship, so the test builds here keep this fork's own: [what's new](../j715/upstream-2026-12-25.md).

| Mac | Board | What you can do now |
| :--- | :--- | :--- |
| MacBook Air 15″ (M4, 2025) | J715 | Runs Windows: see [targets/j715](../j715/README.md) |
| MacBook Air 13″ (M4, 2025) | J713 | **Ready to test**: step 1, then step 2 |
| MacBook Pro 14″ (M4, 2024) | J604 | **Ready to test**: step 1, then step 2 |
| iMac 24″ (M4, 2024), two or four ports | J623, J624 | **Ready to test**: step 1, then step 2 with a USB keyboard |
| Mac mini (M4, 2024) | J773g | **Ready to test**: step 1, then step 2 with a USB keyboard and a display on HDMI |

M4 Pro and M4 Max Macs use a different chip and are not part of this yet.

> [!WARNING]
> This is experimental. It can leave your Mac needing recovery. Back up first, and only try it on a Mac
> whose macOS you could reinstall.

## Why these Macs should work

We compared every address the Windows path uses (keyboard and trackpad, SSD, USB-C, Wi‑Fi and
Bluetooth, power, clock, graphics) in Apple's own device trees for all six M4 Macs, from the public
macOS 15.6.1 restore image. On the MacBook Air 13″ and MacBook Pro 14″ all 42 match the MacBook Air 15″.
On the iMac and Mac mini everything matches except the parts they don't have.

What differs:
- **Wi‑Fi and Bluetooth module.** Each Mac has its own Broadcom module name (Air 15″ kos, Air 13″ garden,
  Pro 14″ guam, iMac paradise or prospero, Mac mini sakhalin). The firmware scripts pick the right files
  for yours.
- **Speakers.** The Air 13″ has four speakers, the Air 15″ and Pro 14″ six. Audio doesn't work yet on any M4.
- **Ports.** The Pro 14″ has a third Thunderbolt port, HDMI and an SD slot. Windows doesn't see them yet.
- **Trackpad size.** aura asks each trackpad for its size at start-up and fits Windows' touchpad to it
  (untested outside the Air 15″; the log shows what the trackpad answered).

## What you need

- Your M4 Mac, and a second computer (a Mac, or Linux) with Python 3.
- A USB-C cable between them.
- A boot entry on your M4 Mac that starts aura. Aurora Silicon's
  [aurora-installer](https://github.com/aurora-silicon/aurora-installer) creates one, or follow the
  J715 notes: a macOS 26.6.2 boot stub (newer stubs reset in iBoot on M4 MacBook Airs), Permissive
  Security, and aura enrolled with `kmutil configure-boot`. The graphics code runs on the GPU firmware of
  macOS 26.6.2 (build 25G83).

## Step 1: hardware check (reads only, changes nothing)

1. Start your M4 Mac from the aura entry. It shows a logo and waits for a computer to connect.
2. Connect the cable to this port on your M4 Mac:
   - MacBook Air and MacBook Pro: the **left port nearest the front**.
   - iMac: the **back port the device tree calls back-right** (port 1). Mac mini: the **middle back port**.
     If nothing shows up, try the next port.
3. On the second computer:

   ```bash
   git clone -b unified-windows https://github.com/aurora-silicon/aura.git
   git clone -b unified-windows https://github.com/john239430/Windows-11-on-Native-Apple-Silicon.git glass
   python3 -m pip install pyserial construct
   ls /dev/cu.usbmodem*          # on Linux: ls /dev/ttyACM*
   AURADEVICE=/dev/cu.usbmodemXXXX python3 glass/targets/m4/tools/m4_check.py --proxyclient aura/proxyclient
   ```

4. The check prints its result and writes `m4-check-<board>-<time>.txt`. It reads your Mac's device tree
   and start-up details over the cable: no writes, nothing started, no disk touched. The report has your
   Mac's model, memory size, screen size and firmware versions. It has no serial number or other identifier.
5. [Open an issue](https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/issues/new) titled
   "M4 check: <your Mac>" and attach the report. Hold the power button to leave aura.

## Step 2: Windows

The test build for these Macs is the J715's, changed only where your Mac differs:

| Piece | What changed for your Mac |
| :--- | :--- |
| aura (hypervisor) | Accepts boards J713 (0x2c) and J604 (0x22) for the built-in keyboard and trackpad, and the iMac J623 (0x24), J624 (0x26) and Mac mini J773g (0x2a) without them. Fits the touchpad to your trackpad's size. Skips the GPU memory reserve on 16 GB Macs. Finds Windows' partition on the SSD by itself (read only), instead of the J715's built-in one |
| Mu (UEFI) | Your Mac's name and model number. Takes its memory size from your Mac at start-up. On the iMac and Mac mini: no battery, lid or built-in keyboard |
| Wi‑Fi and Bluetooth | The same drivers. `copy-firmware.sh` copies your module's firmware from your own macOS |
| Trackpad firmware (MacBooks) | Made from your own Mac's firmware with [`tools/make_tpmtfw.py`](tools/make_tpmtfw.py). Never shipped here |

**iMac and Mac mini:** they have no built-in keyboard, so Windows takes a USB keyboard (or a hub with a
keyboard and mouse) on one USB-C port, the one the device tree calls `hpm1`: on the iMac with two ports the
back-left one, on the iMac with four ports the back-right-middle one, on the Mac mini the back-left one. A
Magic Keyboard works there on its cable. Bluetooth keyboards work once Windows' Bluetooth driver is
installed. On the Mac mini, connect a display to HDMI before turning it on: Windows should appear on
the screen the Mac starts on (untested).

Windows lives in one partition of the internal SSD, with aura and Mu loading from that partition's own
EFI folder. Setting that partition up still takes the J715 tools on a second Mac. If you finished step 1
and want to go on, say so in your issue and we'll walk you through it.

Downloads ([release m4-test-2026.12.07](https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/releases/tag/m4-test-2026.12.07)):
- `m4-test-<board>-2026.12.07.zip` for your Mac: `j713` (MacBook Air 13″), `j604` (MacBook Pro 14″), `j623`
  (iMac, two ports), `j624` (iMac, four ports) or `j773g` (Mac mini). aura's Stage 2 for your Mac's EFI
  partition, and Mu and the loader for Windows' EFI partition. Its README says where each file goes.
  Updated late on 2026-12-07: Stage 2 now sends the SSD's interrupt to the core Windows routes it to. Before,
  disk requests could wait up to 100 ms, and Task Manager showed the SSD almost always busy.
- `bcm4388wcx-m4-1.0.0.22.zip` and `bcm4388bt-m4-1.0.0.6.zip`: the Wi‑Fi and Bluetooth drivers, with the
  scripts that copy your module's firmware.

## What we'll ask you to report

- Step 1's report.
- In step 2: whether Windows starts, then each item as it works or fails (keyboard, trackpad, Wi‑Fi,
  Bluetooth, battery, the USB-C port Windows uses, on the Mac mini the display) and aura's log from the
  second computer.

## For developers

- [`tools/m4_check.py`](tools/m4_check.py): the check above. Its reference values are the J715's.
- [`tools/make_tpmtfw.py`](tools/make_tpmtfw.py): turns a Mac's `J###_Multitouch.im4p` (from its macOS
  restore image) into the trackpad firmware file the MTP coprocessor loads.
- The aura and Mu changes are in this account's forks of
  [aura](https://github.com/john239430/aura/tree/m4-windows) and
  [mu](https://github.com/john239430/mu/tree/m4-windows), branch `m4-windows`.
