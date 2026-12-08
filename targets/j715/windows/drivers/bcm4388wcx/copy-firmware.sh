#!/bin/bash
# SPDX-License-Identifier: MIT
# Run on your Mac (macOS): copies this Mac's own BCM4388 Wi-Fi firmware into FOLDER (the driver package folder,
# or a USB stick), under the names bcm4388wcx.inf expects.
#   bash copy-firmware.sh FOLDER [MODULE]
# MODULE is the Wi-Fi module's name in the device tree (ioreg's wlan "module-instance"): kos on the MacBook Air
# 15" (M4), garden on the 13" (M4), guam on the MacBook Pro 14" (M4), paradise and prospero on the iMac (M4),
# sakhalin on the Mac mini (M4). It is read from this Mac when not given.
#   wlan.trx, wlan.sig, wlan.clmb, wlan.txcb   the module's firmware, signature, regulatory and power tables
#   wlan-nvram.txt                             all of the module's board files, each after "#### FILE: <name>";
#                                              the driver uses the one macOS would, by the chip's OTP
set -e
dest=${1:?usage: bash copy-firmware.sh FOLDER [MODULE]}
module=${2:-$(ioreg -p IODeviceTree -rn wlan -d 1 2>/dev/null |
              sed -n 's/.*"module-instance" = <"\([A-Za-z0-9]*\)">.*/\1/p' | head -1)}
[ -n "$module" ] || { echo "cannot read this Mac's Wi-Fi module name; give it: bash copy-firmware.sh FOLDER kos" >&2; exit 1; }
src=
# The J715's module is a C2 part (tested); elsewhere the newest chip revision that has this module's files.
for d in $([ "$module" = kos ] && echo /usr/share/firmware/wifi/C-4388__s-C2 ||
           ls -d /usr/share/firmware/wifi/C-4388__s-* 2>/dev/null | sort -r); do
    [ -e "$d/$module.trx" ] && { src=$d; break; }
done
[ -n "$src" ] || { echo "no BCM4388 firmware for the \"$module\" module in /usr/share/firmware/wifi" >&2; exit 1; }
mkdir -p "$dest"
for ext in trx sig clmb txcb; do cp -L "$src/$module.$ext" "$dest/wlan.$ext"; done
n=0
: > "$dest/wlan-nvram.txt"
for f in "$src"/P-"$module"_M-*_V-*__m-*.txt; do
    [ -e "$f" ] || continue
    printf '#### FILE: %s\n' "$(basename "$f")" >> "$dest/wlan-nvram.txt"
    cat "$f" >> "$dest/wlan-nvram.txt"
    printf '\n' >> "$dest/wlan-nvram.txt"
    n=$((n + 1))
done
[ $n -gt 0 ] || { echo "no board files P-${module}_M-*.txt in $src" >&2; exit 1; }
echo "copied the \"$module\" module's firmware from $src ($n board files in wlan-nvram.txt)"
ls -la "$dest"
