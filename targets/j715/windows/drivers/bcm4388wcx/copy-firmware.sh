#!/bin/bash
# SPDX-License-Identifier: MIT
# Run on your Mac (macOS): copies this Mac's own BCM4388 Wi-Fi firmware into FOLDER (the driver package
# folder, or a USB stick), under the names bcm4388wcx.inf expects.
#   bash copy-firmware.sh FOLDER [MODULE]
# MODULE is the Wi-Fi module's name in the device tree (ioreg's wlan "module-instance"): kos on the
# MacBook Air 15" (M4), garden on the 13" (M4), guam on the MacBook Pro 14" (M4). It is read from this
# Mac when not given. The driver loads the files under the kos names whatever the module is.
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
one() { # pattern -> its single match
    set -- $src/$1
    [ $# = 1 ] && [ -e "$1" ] || { echo "expected exactly one $src/$pat, found: $* (set NVRAM_TAG to pick one)" >&2; exit 1; }
    echo "$1"
}
mkdir -p "$dest"
for ext in trx sig clmb txcb; do cp -L "$src/$module.$ext" "$dest/kos.$ext"; done
# The board-specific NVRAM: on the J715 (tested) the WLMT one; elsewhere the module's only one, or the one
# NVRAM_TAG names when the module has several (P-<module>_M-<tag>_V-<u|a>__m-<version>.txt).
tag=${NVRAM_TAG:-$([ "$module" = kos ] && echo WLMT || echo '*')}
pat="P-${module}_M-${tag}_V-u__m-*.txt"; cp -L "$(one "$pat")" "$dest/kos-u.txt"
pat="P-${module}_M-${tag}_V-a__m-*.txt"; cp -L "$(one "$pat")" "$dest/kos-a.txt"
echo "copied the \"$module\" module's firmware from $src"
ls -la "$dest"
