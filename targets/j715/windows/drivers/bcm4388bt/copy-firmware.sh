#!/bin/bash
# SPDX-License-Identifier: MIT
# Run on your Mac (macOS): copies this Mac's own BCM4388 Bluetooth firmware into FOLDER (the driver
# package folder, or a USB stick), under the names bcm4388bt.inf expects.
#   bash copy-firmware.sh FOLDER [MODULE]
# MODULE is the module's name in the device tree (ioreg's wlan "module-instance"): kos on the MacBook Air
# 15" (M4), garden on the 13" (M4), guam on the MacBook Pro 14" (M4). It is read from this Mac when not given.
set -e
dest=${1:?usage: bash copy-firmware.sh FOLDER [MODULE]}
module=${2:-$(ioreg -p IODeviceTree -rn wlan -d 1 2>/dev/null |
              sed -n 's/.*"module-instance" = <"\([A-Za-z0-9]*\)">.*/\1/p' | head -1)}
[ -n "$module" ] || { echo "cannot read this Mac's module name; give it: bash copy-firmware.sh FOLDER kos" >&2; exit 1; }
Module=$(printf '%s' "${module:0:1}" | tr '[:lower:]' '[:upper:]')${module:1}   # kos -> Kos
src=/usr/share/firmware/bluetooth
one() { # pattern -> its single match
    set -- $src/$1
    [ $# = 1 ] && [ -e "$1" ] || { echo "expected exactly one $src/$pat, found: $*" >&2; exit 1; }
    echo "$1"
}
mkdir -p "$dest"
if [ "$module" = kos ]; then # the J715's files, as tested
    pat='BCM4388C2_*_PCIE_macOS_Willamette_Kos_CLPC_OS_USI_2*.bin';            cp "$(one "$pat")" "$dest/bt-usi.bin"
    pat='BCM4388C2_*_PCIE_macOS_Willamette_Kos_CLPC_OS_AMKOR_2*.bin';          cp "$(one "$pat")" "$dest/bt-amkor.bin"
    pat='BCM4388C2_Finalv1_PCIE_macOS_Willamette_Kos_CLPC_OS_USI_K_R_*.ptb';   cp "$(one "$pat")" "$dest/bt-usi.ptb"
    pat='BCM4388C2_Finalv1_PCIE_macOS_Willamette_Kos_CLPC_OS_AMKOR_K_R_*.ptb'; cp "$(one "$pat")" "$dest/bt-amkor.ptb"
else # untested: the same file families, named for this module
    pat="BCM4388C*_PCIE_macOS_*_${Module}_*_USI_*.bin";   cp "$(one "$pat")" "$dest/bt-usi.bin"
    pat="BCM4388C*_PCIE_macOS_*_${Module}_*_AMKOR_*.bin"; cp "$(one "$pat")" "$dest/bt-amkor.bin"
    pat="BCM4388C*_PCIE_macOS_*_${Module}_*_USI_*.ptb";   cp "$(one "$pat")" "$dest/bt-usi.ptb"
    pat="BCM4388C*_PCIE_macOS_*_${Module}_*_AMKOR_*.ptb"; cp "$(one "$pat")" "$dest/bt-amkor.ptb"
fi
echo "copied the \"$module\" module's Bluetooth firmware"
ls -la "$dest"
