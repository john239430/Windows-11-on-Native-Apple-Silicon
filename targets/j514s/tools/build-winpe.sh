#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build the automated J514s WinPE RAMdisk (both QEMU-bootable GPT FAT32 image
# and Mu-appended NTASIRDK v2 image).  This script prepares the J514s content
# -- boot.wim with the AIC HAL extension, AppleNvme and the installer, and a
# test-signing BCD -- and leaves the FAT image itself to the generic
# tools/build-winpe-fat-ramdisk.sh.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: build-winpe.sh [options]

Options:
  --base-boot-wim PATH   Source Windows 11 ARM64 boot.wim (index 2 = Setup)
  --iso-boot-tree PATH   Directory containing efi/ and boot/ from Windows ISO
  --drivers-dir PATH     Directory containing signed aic-hal/ and AppleNvme/
  --install-wim PATH     Optional install.wim to extract certutil.exe into WinPE
  --output-dir PATH      Output directory for built WinPE artifacts
  --slack-mib N          Extra FAT32 free space in MiB (default: 96)
  -h, --help             Show this help
EOF
}

script_dir=${0:A:h}
target_dir=${script_dir:h}
glass_dir=${target_dir:h:h}

base_boot_wim=""
iso_boot_tree=""
drivers_dir=""
install_wim=""
output_dir=""
slack_mib=96

while (($# > 0)); do
    case "$1" in
        --base-boot-wim) base_boot_wim=${2:?missing --base-boot-wim}; shift 2 ;;
        --iso-boot-tree) iso_boot_tree=${2:?missing --iso-boot-tree}; shift 2 ;;
        --drivers-dir)   drivers_dir=${2:?missing --drivers-dir}; shift 2 ;;
        --install-wim)   install_wim=${2:?missing --install-wim}; shift 2 ;;
        --output-dir)    output_dir=${2:?missing --output-dir}; shift 2 ;;
        --slack-mib)     slack_mib=${2:?missing --slack-mib}; shift 2 ;;
        -h|--help)       usage; exit 0 ;;
        *)               print -u2 "Unknown option: $1"; usage >&2; exit 2 ;;
    esac
done

for req_arg in base_boot_wim iso_boot_tree drivers_dir output_dir; do
    [[ -n ${(P)req_arg} ]] || { print -u2 "ERROR: --${req_arg//_/-} is required"; exit 2; }
done

hal_dll="$drivers_dir/aic-hal/HalExtAppleInterruptController.dll"
nvme_inf="$drivers_dir/AppleNvme/AppleNvme.inf"
nvme_sys="$drivers_dir/AppleNvme/AppleNvme.sys"
nvme_cat="$drivers_dir/AppleNvme/AppleNvme.cat"
test_cer="$drivers_dir/cert/aurora-j514s-test.cer"
winpeshl_src="$target_dir/winpe/winpeshl.ini"
installer_src="$target_dir/winpe/aurora-j514s-install.cmd"
fat_builder="$glass_dir/tools/build-winpe-fat-ramdisk.sh"

for f in \
    "$base_boot_wim" \
    "$iso_boot_tree/efi/boot/bootaa64.efi" \
    "$iso_boot_tree/efi/microsoft/boot/bcd" \
    "$iso_boot_tree/boot/boot.sdi" \
    "$hal_dll" \
    "$nvme_inf" \
    "$nvme_sys" \
    "$winpeshl_src" \
    "$installer_src" \
    "$fat_builder"; do
    [[ -f $f ]] || { print -u2 "ERROR: missing required input: $f"; exit 2; }
done

export PATH="/opt/homebrew/sbin:/opt/homebrew/bin:$PATH"
for cmd in wimlib-imagex hivexsh python3 shasum; do
    command -v "$cmd" >/dev/null || { print -u2 "ERROR: required tool not found: $cmd"; exit 2; }
done

mkdir -p "$output_dir"
work="$output_dir/work"
rm -rf "$work"
mkdir -p "$work/runtime" "$work/bcd" "$work/nvme"

# 1. Prepare canonical CRLF WinPE scripts.
python3 - "$winpeshl_src" "$work/runtime/winpeshl.ini" \
    "$installer_src" "$work/runtime/aurora-j514s-install.cmd" <<'PY'
from pathlib import Path
import sys
for src, dst in zip(sys.argv[1::2], sys.argv[2::2]):
    text = Path(src).read_text(encoding="utf-8").replace("\r\n", "\n")
    Path(dst).write_bytes(text.replace("\n", "\r\n").encode("utf-8"))
PY

# 2. Copy base boot.wim and patch offline SYSTEM hive for AicHal (VEN_APPL&DEV_0008).
boot_wim="$output_dir/boot.wim"
rm -f "$boot_wim"
cp "$base_boot_wim" "$boot_wim"
chmod u+w "$boot_wim"

print "[1/4] Patching WinPE SYSTEM hive with Apple AIC HAL Extension (VEN_APPL&DEV_0008)..."
wimlib-imagex extract "$boot_wim" 2 Windows/System32/config/SYSTEM \
    --preserve-dir-structure --dest-dir="$work/runtime" >/dev/null
system_hive="$work/runtime/Windows/System32/config/SYSTEM"
chmod u+w "$system_hive"

{
    print -r -- 'cd \ControlSet001\Control\OSExtensionDatabase'
    print -r -- 'add VEN_APPL&DEV_0008'
    print -r -- 'cd VEN_APPL&DEV_0008'
    print -r -- 'setval 1'
    print -r -- 'HALExtension'
    print -r -- 'string:HalExtAppleInterruptController.dll'
    print -r -- 'commit'
    print -r -- 'quit'
} > "$work/runtime/bind-aichal.hivex"
hivexsh -w -f "$work/runtime/bind-aichal.hivex" "$system_hive"

readback_hal=$(printf 'cd \\ControlSet001\\Control\\OSExtensionDatabase\\VEN_APPL&DEV_0008\nlsval HALExtension\nquit\n' | hivexsh "$system_hive")
[[ $readback_hal == "HalExtAppleInterruptController.dll" ]] || {
    print -u2 "ERROR: WinPE SYSTEM OSEDB readback mismatch: $readback_hal"
    exit 3
}

# 3. Update boot.wim index 2 with AicHal, patched SYSTEM, AppleNvme (+cat), certs, winpeshl.ini, and installer.
print "[2/4] Updating boot.wim index 2 with AicHal, AppleNvme, and automated installer..."
cp "$nvme_inf" "$nvme_sys" "$work/nvme/"
[[ -f $nvme_cat ]] && cp "$nvme_cat" "$work/nvme/"
mkdir -p "$work/certs"
[[ -f $test_cer ]] && cp "$test_cer" "$work/certs/"
certutil_bin=""
if [[ -n $install_wim && -f $install_wim ]]; then
    mkdir -p "$work/tools-extract"
    wimlib-imagex extract "$install_wim" 2 Windows/System32/certutil.exe \
        --preserve-dir-structure --dest-dir="$work/tools-extract" >/dev/null
    certutil_bin="$work/tools-extract/Windows/System32/certutil.exe"
fi
{
    print -r -- "add '$hal_dll' '\\Windows\\System32\\HalExtAppleInterruptController.dll'"
    print -r -- "add '$system_hive' '\\Windows\\System32\\config\\SYSTEM'"
    print -r -- "add '$work/runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
    print -r -- "add '$work/runtime/aurora-j514s-install.cmd' '\\Windows\\System32\\aurora-j514s-install.cmd'"
    print -r -- "add '$work/nvme' '\\aurora\\drivers\\AppleNvme'"
    [[ -f $test_cer ]] && print -r -- "add '$work/certs' '\\aurora\\certs'"
    [[ -n $certutil_bin && -f $certutil_bin ]] && print -r -- "add '$certutil_bin' '\\Windows\\System32\\certutil.exe'"
} > "$work/runtime/wim-update.txt"

wimlib-imagex update "$boot_wim" 2 --check < "$work/runtime/wim-update.txt" >/dev/null
wimlib-imagex verify "$boot_wim" >/dev/null

# Verify readback from updated WIM.
mkdir -p "$work/readback"
wimlib-imagex extract "$boot_wim" 2 \
    Windows/System32/HalExtAppleInterruptController.dll \
    Windows/System32/winpeshl.ini \
    Windows/System32/aurora-j514s-install.cmd \
    aurora/drivers/AppleNvme/AppleNvme.sys \
    --preserve-dir-structure --dest-dir="$work/readback" >/dev/null
cmp -s "$hal_dll" "$work/readback/Windows/System32/HalExtAppleInterruptController.dll"
cmp -s "$nvme_sys" "$work/readback/aurora/drivers/AppleNvme/AppleNvme.sys"
cmp -s "$work/runtime/winpeshl.ini" "$work/readback/Windows/System32/winpeshl.ini"
cmp -s "$work/runtime/aurora-j514s-install.cmd" "$work/readback/Windows/System32/aurora-j514s-install.cmd"

# 4. Patch a copy of the WinPE BCD for testsigning=Yes (16000049) and
#    nointegritychecks=Yes (16000048).
print "[3/4] Patching WinPE BCD with testsigning=Yes and nointegritychecks=Yes..."
bcd_file="$work/bcd/bcd"
cp "$iso_boot_tree/efi/microsoft/boot/bcd" "$bcd_file"
chmod u+w "$bcd_file"
{
    for obj in '{7619dcc9-fafe-11d9-b411-000476eba25f}' '{9dea862c-5cdd-4e70-acc1-f32b344d4795}'; do
        print -r -- "cd \\Objects\\$obj\\Elements"
        print -r -- 'add 16000048'
        print -r -- 'cd 16000048'
        print -r -- 'setval 1'
        print -r -- 'Element'
        print -r -- 'hex:3:01'
        print -r -- 'cd ..'
        print -r -- 'add 16000049'
        print -r -- 'cd 16000049'
        print -r -- 'setval 1'
        print -r -- 'Element'
        print -r -- 'hex:3:01'
    done
    print -r -- 'commit'
    print -r -- 'quit'
} > "$work/runtime/patch-bcd.hivex"
hivexsh -w -f "$work/runtime/patch-bcd.hivex" "$bcd_file"

bcd_ts=$(printf 'cd \\Objects\\{7619dcc9-fafe-11d9-b411-000476eba25f}\\Elements\\16000049\nlsval\nquit\n' | hivexsh "$bcd_file")
print -r -- "$bcd_ts" | grep -Fq '"Element"=hex(3):01' || {
    print -u2 "ERROR: WinPE BCD testsigning readback failed: $bcd_ts"
    exit 3
}

# 5. The FAT32 image, its GPT wrapper and the NTASIRDK v2 appended form come
#    from the generic builder.
print "[4/4] Building the FAT RAMdisk (tools/build-winpe-fat-ramdisk.sh)..."
gpt_img="$output_dir/winpe-gpt.img"
appended_img="$output_dir/winpe-appended.img"
rm -f "$gpt_img" "$appended_img"
WINDOWS_SETUP_TREE="$iso_boot_tree" \
WINPE_BOOT_BCD="$bcd_file" \
WINPE_FAT_SLACK_MIB="$slack_mib" \
WINPE_APPENDED_OUTPUT="$appended_img" \
WINPE_FAT_TOOL="${WINPE_FAT_TOOL:-mtools}" \
    "$fat_builder" "$boot_wim" "$gpt_img"

# Clean bulky intermediate work directory.
rm -rf "$work"

print ""
print "=== WinPE RAMdisk Build Complete ==="
shasum -a 256 "$boot_wim" "$gpt_img" "$appended_img"
