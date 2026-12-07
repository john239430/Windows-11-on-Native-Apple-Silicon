#!/bin/bash
# SPDX-License-Identifier: MIT
# Run on your Mac (macOS): copies this Mac's own BCM4388 "kos" Wi-Fi firmware into FOLDER (the driver
# package folder, or a USB stick), under the names bcm4388wcx.inf expects.
#   bash copy-firmware.sh FOLDER
set -e
dest=${1:?usage: bash copy-firmware.sh FOLDER}
src=/usr/share/firmware/wifi/C-4388__s-C2
[ -d "$src" ] || { echo "no $src: this is not a Mac with the BCM4388 (kos) module" >&2; exit 1; }
mkdir -p "$dest"
cp -L "$src/kos.trx" "$src/kos.sig" "$src/kos.clmb" "$src/kos.txcb" "$dest/"
cp -L "$src/P-kos_M-WLMT_V-u__m-4.9.txt" "$dest/kos-u.txt"
cp -L "$src/P-kos_M-WLMT_V-a__m-4.9.txt" "$dest/kos-a.txt"
ls -la "$dest"
