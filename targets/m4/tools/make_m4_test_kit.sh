#!/bin/bash
# SPDX-License-Identifier: MIT
# Package one M4 Mac's test kit (the layout of the release's m4-test-<board>-<date>.zip):
#   tools/make_m4_test_kit.sh BOARD FD STAGE2_BIN LOADER_IMG OUT_DIR DATE
set -euo pipefail
b=$1 fd=$2 stage2=$3 loader=$4 out=$5 date=$6
case $b in
  j713) mac="MacBook Air 13-inch (M4, 2025)"; desk=0;;
  j604) mac="MacBook Pro 14-inch (M4, 2024)"; desk=0;;
  j623) mac="iMac 24-inch (M4, 2024, two ports)"; desk=1;;
  j624) mac="iMac 24-inch (M4, 2024, four ports)"; desk=1;;
  j773g) mac="Mac mini (M4, 2024)"; desk=1;;
  *) echo "unknown board $b" >&2; exit 1;;
esac
MB=$(echo "$b" | tr a-z A-Z)
K="${out:?}/m4-test-$b"
mkdir -p "$K/Mac EFI partition/m1n1" "$K/Windows disk EFI partition/AURA"
cp "$stage2" "$K/Mac EFI partition/m1n1/boot-ctxr.bin"
gzip -9 -n -c "$fd" > "$K/Windows disk EFI partition/AURA/MU.GZ"
gzip -9 -n -c "$loader" > "$K/Windows disk EFI partition/AURA/LOADER.GZ"
{
cat <<TXT
Windows 11 test kit for the $mac, board $MB. Untested on this Mac: please report what happens.
Guide: https://github.com/john239430/Windows-11-on-Native-Apple-Silicon/tree/unified-windows/targets/m4

Mac EFI partition/m1n1/boot-ctxr.bin
    aura Stage 2 (hypervisor) for the EFI partition your aura boot entry loads from. It waits 10 seconds
    for a computer on USB, then starts Windows from the internal SSD by itself. It finds Windows'
    partition on its own (read only). Keep a copy of the boot-ctxr.bin you replace.
    Source: https://github.com/john239430/aura/tree/m4-windows (make WINDOWS=1 CHAINLOADING=1
    ESP_STAGE2=1 AUTOLAUNCH=1 NO_KBOOT=1)

Windows disk EFI partition/AURA/
    MU.GZ      Project Mu UEFI firmware for this Mac (https://github.com/john239430/mu/tree/m4-windows,
               Tools/mu-build $b --with vnvme), gzip.
    LOADER.GZ  a small RAM disk with the aura UEFI loader, which starts Windows Boot Manager from Windows'
               own disk (source: targets/m4/boot in the repository above).
    Put this AURA folder on the EFI partition of Windows' disk.

TXT
if [ $desk = 0 ]; then cat <<TXT
Also needed, from your own Mac (never shipped here):
    TPFW.GZ    the trackpad firmware: take Firmware/${MB}_Multitouch.im4p from Apple's macOS restore image
               (IPSW) for your Mac, then
                   python3 make_tpmtfw.py ${MB}_Multitouch.im4p tpmtfw.bin && gzip -9 -n -c tpmtfw.bin > TPFW.GZ
               (make_tpmtfw.py is in targets/m4/tools) and put TPFW.GZ next to MU.GZ.
    Wi-Fi and Bluetooth firmware: copy-firmware.sh in the driver downloads copies your module's files.
TXT
else cat <<TXT
This Mac has no built-in keyboard: plug a USB keyboard (or a Magic Keyboard on its cable) into the USB-C
port the guide names before you turn the Mac on. No trackpad firmware is needed.
Also needed, from your own Mac (never shipped here):
    Wi-Fi and Bluetooth firmware: copy-firmware.sh in the driver downloads copies your module's files.
TXT
fi
echo
echo "No Apple or Microsoft files are in this kit."
} > "$K/README.txt"
(cd "$out" && find "m4-test-$b" -type f ! -name SHA256SUMS.txt | sort | while read -r f; do shasum -a 256 "$f"; done > "m4-test-$b/SHA256SUMS.txt" && rm -f "m4-test-$b-$date.zip" && zip -q -r -X "m4-test-$b-$date.zip" "m4-test-$b")
echo "$out/m4-test-$b-$date.zip"
