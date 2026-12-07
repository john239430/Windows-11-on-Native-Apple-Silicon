#!/bin/bash
# SPDX-License-Identifier: MIT
# Run on your Mac (macOS): copies this Mac's own BCM4388 C2 "Kos" Bluetooth firmware into FOLDER (the
# driver package folder, or a USB stick), under the names bcm4388bt.inf expects.
#   bash copy-firmware.sh FOLDER
set -e
dest=${1:?usage: bash copy-firmware.sh FOLDER}
src=/usr/share/firmware/bluetooth
one() { # pattern -> the single match
    set -- $src/$1
    [ -e "$1" ] || { echo "no $src file matching that name: not a Mac with the BCM4388 (Kos) module" >&2; exit 1; }
    echo "$1"
}
mkdir -p "$dest"
cp "$(one 'BCM4388C2_*_PCIE_macOS_Willamette_Kos_CLPC_OS_USI_2*.bin')" "$dest/bt-usi.bin"
cp "$(one 'BCM4388C2_*_PCIE_macOS_Willamette_Kos_CLPC_OS_AMKOR_2*.bin')" "$dest/bt-amkor.bin"
cp "$(one 'BCM4388C2_Finalv1_PCIE_macOS_Willamette_Kos_CLPC_OS_USI_K_R_*.ptb')" "$dest/bt-usi.ptb"
cp "$(one 'BCM4388C2_Finalv1_PCIE_macOS_Willamette_Kos_CLPC_OS_AMKOR_K_R_*.ptb')" "$dest/bt-amkor.ptb"
ls -la "$dest"
