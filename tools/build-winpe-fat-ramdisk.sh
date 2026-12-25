#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build a raw FAT WinPE image accepted by Mu's appended-RAMdisk helper.
#
# Environment:
#   WINDOWS_SETUP_TREE     ISO tree holding efi/ and boot/ (default: the
#                          hvf-aic3-driver tree under AURORA_ASAHI_WORKSPACE)
#   WINPE_BOOT_BCD         BCD to install (default: the setup tree's)
#   WINPE_FAT_SLACK_MIB    free space in the FAT volume, 16..256 (default 128)
#   WINPE_APPENDED_OUTPUT  also write the image with its NTASIRDK v2 header
#                          prepended, the form Mu loads appended to its FD
#   WINPE_FAT_TOOL         hdiutil (default) or mtools: mkfs.fat + mcopy,
#                          for hosts where hdiutil cannot create images
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
if [[ -n ${WINDOWS_SETUP_TREE:-} ]]; then
    setup_tree=$WINDOWS_SETUP_TREE
else
    asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE or WINDOWS_SETUP_TREE}
    setup_tree=$asahi_root/build/vm/hvf-aic3-driver/iso-tree
fi
boot_bcd=${WINPE_BOOT_BCD:-$setup_tree/efi/microsoft/boot/bcd}
slack_mib=${WINPE_FAT_SLACK_MIB:-128}
boot_wim=${1:?usage: build-winpe-fat-ramdisk.sh BOOT.WIM OUTPUT.IMG}
output=${2:?usage: build-winpe-fat-ramdisk.sh BOOT.WIM OUTPUT.IMG}
header_tool=$script_dir/prepare-appended-fat-ramdisk.py

for required in \
    "$boot_wim" \
    "$setup_tree/efi/boot/bootaa64.efi" \
    "$boot_bcd" \
    "$setup_tree/boot/boot.sdi" \
    "$header_tool"; do
    [[ -f $required ]] || { print -u2 "missing WinPE FAT input: $required"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite WinPE image: $output"; exit 2; }
appended_output=${WINPE_APPENDED_OUTPUT:-}
[[ -z $appended_output || ! -e $appended_output ]] || {
    print -u2 "refusing to overwrite appended WinPE image: $appended_output"
    exit 2
}
fat_tool=${WINPE_FAT_TOOL:-hdiutil}
case $fat_tool in
    hdiutil) fat_commands=(hdiutil dd) ;;
    mtools)
        export PATH="/opt/homebrew/opt/dosfstools/sbin:$PATH"
        fat_commands=(mkfs.fat mcopy)
        ;;
    *) print -u2 "WINPE_FAT_TOOL must be hdiutil or mtools"; exit 2 ;;
esac
for command_name in $fat_commands ditto shasum python3; do
    command -v $command_name >/dev/null || {
        print -u2 "$command_name is required"; exit 2
    }
done
[[ $slack_mib == <-> && $slack_mib -ge 16 && $slack_mib -le 256 ]] || {
    print -u2 'WINPE_FAT_SLACK_MIB must be an integer from 16 through 256'
    exit 2
}

work=$(mktemp -d "${TMPDIR:-/tmp}/aurora-winpe-fat.XXXXXX")
attached_device=
cleanup() {
    if [[ -n $attached_device ]]; then
        hdiutil detach "$attached_device" >/dev/null 2>&1 || true
    fi
    chflags -R nouchg,noschg "$work" >/dev/null 2>&1 || true
    chmod -R u+w "$work" >/dev/null 2>&1 || true
    rm -rf -- "$work"
}
trap cleanup EXIT

mkdir -p "$work/root/sources" "${output:h}"
COPYFILE_DISABLE=1 ditto "$setup_tree/efi" "$work/root/efi"
COPYFILE_DISABLE=1 ditto "$setup_tree/boot" "$work/root/boot"
cp -c "$boot_wim" "$work/root/sources/boot.wim"
# ditto preserves the setup tree's read-only modes, so the bootmgfw.efi publish
# below fails with "Permission denied" on a directory it has to write into.
chmod -R u+w "$work/root"
COPYFILE_DISABLE=1 cp "$boot_bcd" "$work/root/efi/microsoft/boot/bcd"
cmp -s "$boot_bcd" "$work/root/efi/microsoft/boot/bcd" || {
    print -u2 "WinPE BCD copy verification failed"
    exit 2
}

# Mu's BootRamdiskHelperDxe builds its load option against the hardcoded path
# \EFI\Microsoft\Boot\bootmgfw.efi. WinPE media ships the boot manager only
# under the removable-media name efi/boot/bootaa64.efi, so BDS expanded the
# option to <null string> and silently fell through to the internal ESP.
# Publish the same binary under the path Mu asks for.
if [[ ! -e "$work/root/efi/microsoft/boot/bootmgfw.efi" ]]; then
    [[ -e "$work/root/efi/boot/bootaa64.efi" ]] || {
        print -u2 "WinPE tree has neither efi/microsoft/boot/bootmgfw.efi nor efi/boot/bootaa64.efi"
        exit 2
    }
    mkdir -p "$work/root/efi/microsoft/boot"
    COPYFILE_DISABLE=1 cp "$work/root/efi/boot/bootaa64.efi" \
        "$work/root/efi/microsoft/boot/bootmgfw.efi"
fi

content_bytes=$(python3 - "$work/root" <<'PY'
from pathlib import Path
import sys
root = Path(sys.argv[1])
print(sum(path.stat().st_size for path in root.rglob("*") if path.is_file()))
PY
)
image_bytes=$((content_bytes + slack_mib * 1024 * 1024))
image_bytes=$((((image_bytes + 0xFFFFFF) / 0x1000000) * 0x1000000))
((image_bytes <= 0x40000000)) || {
    print -u2 "WinPE FAT image exceeds Mu's 1 GiB contract: $image_bytes bytes"
    exit 2
}

flat_image=$work/aurora-winpe-flat.img
if [[ $fat_tool == mtools ]]; then
    mkfs.fat -F 32 -S 512 -a -g 64/32 --mbr=n -n AURORA_PE \
        -C "$flat_image" "$((image_bytes / 1024))" >/dev/null
    MTOOLS_SKIP_CHECK=1 mcopy -s -i "$flat_image" \
        "$work/root/efi" "$work/root/boot" "$work/root/sources" ::/
else
    image_base=$work/aurora-winpe
    COPYFILE_DISABLE=1 hdiutil create -quiet -srcfolder "$work/root" \
        -sectors "$((image_bytes / 512))" -fs 'MS-DOS FAT32' \
        -volname AURORA_WINPE -layout NONE "$image_base"
    generated=$image_base.dmg
    attach_plist=$work/attach.plist
    hdiutil attach -readonly -nomount -plist "$generated" > "$attach_plist"
    attached_device=$(python3 - "$attach_plist" <<'PY'
import pathlib, plistlib, sys
record = plistlib.loads(pathlib.Path(sys.argv[1]).read_bytes())
devices = [
    entry.get("dev-entry")
    for entry in record.get("system-entities", [])
    if entry.get("dev-entry")
]
if len(devices) != 1:
    raise SystemExit(f"expected one layout-NONE device, got {devices!r}")
print(devices[0])
PY
)
    dd if="/dev/r${attached_device#/dev/}" of="$flat_image" bs=1048576 status=none
    hdiutil detach "$attached_device" >/dev/null
    attached_device=
fi

# Either tool produces a bare FAT volume with no partition table.
# BootRamdiskHelperDxe registers that fine and then hard-requires the exact
# VirtualDisk/HD(1,GPT) data child with UniquePartitionGUID
# 4E544153-492D-4742-9414-000000000002, which EDK2's PartitionDxe can only
# publish for a GPT disk -- so a flat image dead-ends in ConnectController and
# the firmware silently boots the internal ESP instead. Wrap it here so every
# image is born bootable rather than patched afterwards.
rm -f "$output"
python3 "${0:h}/wrap-fat-ramdisk-gpt.py" --input "$flat_image" --output "$output" >/dev/null

header=$work/header.bin
python3 "$header_tool" --input "$output" --header-output "$header" >/dev/null
print "WinPE FAT ramdisk ready: $output"
if [[ -n $appended_output ]]; then
    mkdir -p "${appended_output:h}"
    cat "$header" "$output" > "$appended_output"
    print "WinPE appended ramdisk ready: $appended_output"
    shasum -a 256 "$appended_output"
fi
shasum -a 256 "$output" "$boot_wim"
