#!/bin/zsh
# SPDX-License-Identifier: MIT
# Generate Windows SHA-256 .cat catalogs for all J514s baseline drivers in a
# single throwaway QEMU ARM64 WinPE pass, then Authenticode-sign and verify them.
set -euo pipefail

# The workspace holding build/ and work/ (the folder that contains this repo).
# Override with AURORA_ASAHI_WORKSPACE.
repo_root=${0:A:h:h:h:h}
root=${AURORA_ASAHI_WORKSPACE:-${repo_root:h}}
drivers_dir="$root/build/signed-drivers"
makecat_exe="$root/build/deps/windows-sdk-cpp-26100.6584/package/c/bin/10.0.26100.0/arm64/makecat.exe"
wdk_certs="$root/build/deps/wdk-arm64-26100.6584/package/c/tools/certificates"
base_wim="$root/work/iso-inspect/boot.wim"
iso_tree="$root/work/iso-boot-tree"
wrap_tool="$repo_root/tools/wrap-fat-ramdisk-gpt.py"
edk2_code="/opt/homebrew/share/qemu/edk2-aarch64-code.fd"
work="$root/work/catalog-gen"

export PATH="/opt/homebrew/opt/dosfstools/sbin:/opt/homebrew/sbin:/opt/homebrew/bin:$PATH"

rm -rf "$work"
mkdir -p "$work/stage/pkgs" "$work/winpe/fat-root/sources" "$work/out"

# 1. Stage all 10 driver packages + CDF files.
cat_cmd="$work/stage/run-makecat.cmd"
{
    print -r -- '@echo off'
    print -r -- 'setlocal EnableExtensions EnableDelayedExpansion'
    print -r -- 'set "D=%~d0"'
    print -r -- 'set "LOG=!D!\makecat.log"'
    print -r -- 'echo === Aurora MakeCat Batch === >"!LOG!"'
    print -r -- 'set "RC=0"'
} > "$cat_cmd"

add_pkg() {
    local name=$1 inf=$2 bin=$3 catname=$4
    mkdir -p "$work/stage/pkgs/$name"
    cp "$drivers_dir/$name/$inf" "$work/stage/pkgs/$name/"
    cp "$drivers_dir/$name/$bin" "$work/stage/pkgs/$name/"
    python3 - "$work/stage/pkgs/$name/${catname%.cat}.cdf" "$catname" "$inf" "$bin" <<'PY'
from pathlib import Path
import sys
out, catname, inf, binfile = sys.argv[1:]
lines = [
    "[CatalogHeader]",
    f"Name={catname}",
    r"ResultDir=.\\",
    "PublicVersion=0x00000001",
    "CatalogVersion=2",
    "HashAlgorithms=SHA256",
    "EncodingType=0x00010001",
    "CATATTR1=0x10010001:OSAttr:2:10.0_ARM64",
    "",
    "[CatalogFiles]",
    f"<HASH>{inf}={inf}",
    f"<HASH>{binfile}={binfile}",
]
# Fix single backslash in ResultDir
lines[2] = "ResultDir=.\\"
Path(out).write_bytes(("\r\n".join(lines) + "\r\n").encode("ascii"))
PY
    {
        print -r -- "echo --- $name --- >>\"!LOG!\""
        print -r -- "pushd \"!D!\\pkgs\\$name\""
        print -r -- "\"!D!\\makecat.exe\" -v \"${catname%.cat}.cdf\" >>\"!LOG!\" 2>&1"
        print -r -- 'if errorlevel 1 set "RC=1"'
        print -r -- 'popd'
    } >> "$cat_cmd"
}

add_pkg AppleNvme AppleNvme.inf AppleNvme.sys AppleNvme.cat
add_pkg AppleSerial AppleSerial.inf AppleSerial.sys AppleSerial.cat
add_pkg AppleSmcGpio AppleSmcGpio.inf AppleSmcGpio.sys AppleSmcGpio.cat
add_pkg AppleSmcBattery AppleSmcBattery.inf AppleSmcBattery.sys AppleSmcBattery.cat
add_pkg AppleSmcButtons AppleSmcButtons.inf AppleSmcButtons.sys AppleSmcButtons.cat
add_pkg AppleSmcSensors AppleSmcSensors.inf AppleSmcSensors.sys AppleSmcSensors.cat
add_pkg AppleKbdBacklight AppleKbdBacklight.inf AppleKbdBacklight.sys AppleKbdBacklight.cat
add_pkg AppleMtpHid AppleMtpHid.inf AppleMtpHid.sys AppleMtpHid.cat
add_pkg AppleAopSensors AppleAopSensors.inf AppleAopSensors.sys AppleAopSensors.cat
add_pkg AppleTypeC AppleTypeC.inf AppleTypeC.sys AppleTypeC.cat
add_pkg aic-hal HalExtAppleInterruptController.inf HalExtAppleInterruptController.dll HalExtAppleInterruptController.cat

{
    print -r -- 'echo !RC!>"!D!\makecat.result"'
    print -r -- 'wpeutil shutdown'
} >> "$cat_cmd"

# Convert batch file to CRLF.
python3 - "$cat_cmd" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
t = p.read_text(encoding="utf-8").replace("\r\n", "\n")
p.write_bytes(t.replace("\n", "\r\n").encode("utf-8"))
PY

cp "$makecat_exe" "$work/stage/makecat.exe"

# 2. Build 64 MiB FAT32 work disk (GPT-wrapped).
flat_work="$work/work-flat.img"
mkfs.fat -F 32 -S 512 -a -g 64/32 --mbr=n -n CATWORK -C "$flat_work" 65536 >/dev/null
MTOOLS_SKIP_CHECK=1 mcopy -s -i "$flat_work" "$work/stage/makecat.exe" "$work/stage/run-makecat.cmd" "$work/stage/pkgs" ::/
python3 "$wrap_tool" --input "$flat_work" --output "$work/work-gpt.img" --label CATWORK --partition-guid 4E544153-492D-4742-9414-000000000099 >/dev/null

# 3. Build minimal throwaway WinPE that finds run-makecat.cmd and executes it.
cat_boot_wim="$work/winpe/boot.wim"
cp "$base_wim" "$cat_boot_wim"
chmod u+w "$cat_boot_wim"

python3 - "$work/winpe/winpeshl.ini" "$work/winpe/launch-cat.cmd" <<'PY'
from pathlib import Path
import sys
Path(sys.argv[1]).write_bytes(b"[LaunchApps]\r\nX:\\Windows\\System32\\cmd.exe, /c X:\\Windows\\System32\\launch-cat.cmd\r\n")
cmd = "\r\n".join([
    "@echo off",
    "wpeinit",
    "for /L %%T in (1,1,10) do (",
    "  for %%D in (C D E F G H) do (",
    "    if exist \"%%D:\\run-makecat.cmd\" (",
    "      call \"%%D:\\run-makecat.cmd\"",
    "      wpeutil shutdown",
    "      exit /b 0",
    "    )",
    "  )",
    "  ping -n 2 127.0.0.1 >nul",
    ")",
    "wpeutil shutdown",
]) + "\r\n"
Path(sys.argv[2]).write_bytes(cmd.encode("ascii"))
PY

{
    print -r -- "add '$work/winpe/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
    print -r -- "add '$work/winpe/launch-cat.cmd' '\\Windows\\System32\\launch-cat.cmd'"
} | wimlib-imagex update "$cat_boot_wim" 2 --check >/dev/null

cp -R "$iso_tree/efi" "$work/winpe/fat-root/efi"
cp -R "$iso_tree/boot" "$work/winpe/fat-root/boot"
chmod -R u+w "$work/winpe/fat-root"
cp "$work/winpe/fat-root/efi/boot/bootaa64.efi" "$work/winpe/fat-root/efi/microsoft/boot/bootmgfw.efi"
cp "$cat_boot_wim" "$work/winpe/fat-root/sources/boot.wim"

flat_pe="$work/winpe-flat.img"
mkfs.fat -F 32 -S 512 -a -g 64/32 --mbr=n -n CATPE -C "$flat_pe" $((752 * 1024)) >/dev/null
MTOOLS_SKIP_CHECK=1 mcopy -s -i "$flat_pe" "$work/winpe/fat-root/efi" "$work/winpe/fat-root/boot" "$work/winpe/fat-root/sources" ::/
python3 "$wrap_tool" --input "$flat_pe" --output "$work/winpe-gpt.img" --label CATPE >/dev/null

# 4. Run QEMU ARM64 HVF to execute MakeCat for all 10 packages.
print "Running QEMU ARM64 MakeCat batch..."
truncate -s 67108864 "$work/efivars.fd"
qemu-system-aarch64 \
    -M virt,highmem=on -accel hvf -cpu host -smp 4 -m 4096 \
    -drive if=pflash,format=raw,readonly=on,file="$edk2_code" \
    -drive if=pflash,format=raw,file="$work/efivars.fd" \
    -device ramfb -device qemu-xhci -device usb-kbd \
    -drive id=pe,if=none,format=raw,readonly=on,file="$work/winpe-gpt.img" \
    -device nvme,drive=pe,serial=CATPE001,bootindex=1 \
    -drive id=cw,if=none,format=raw,file="$work/work-gpt.img" \
    -device nvme,drive=cw,serial=CATWK001 \
    -display none -serial "file:$work/serial.log" -no-reboot

# 5. Extract FAT partition from work-gpt.img (partition starts at offset 2048*512 = 1048576).
print "Extracting generated .cat files and signing with osslsigncode..."
MTOOLS_SKIP_CHECK=1 mcopy -i "$work/work-gpt.img@@1048576" ::/makecat.result ::/makecat.log "$work/out/"
cat "$work/out/makecat.log"
rc=$(tr -d '\r\n[:space:]' < "$work/out/makecat.result")
[[ $rc == "0" ]] || { print -u2 "ERROR: MakeCat failed with exit code $rc"; exit 3; }

sign_and_install() {
    local name=$1 catname=$2 bin=$3 pfx=$4 pass=$5
    MTOOLS_SKIP_CHECK=1 mcopy -i "$work/work-gpt.img@@1048576" "::/pkgs/$name/$catname" "$work/out/$catname.unsigned"
    rm -f "$work/out/$catname"
    osslsigncode sign -pkcs12 "$pfx" -pass "$pass" -h sha256 \
        -n "Aurora Silicon $name catalog" \
        -in "$work/out/$catname.unsigned" -out "$work/out/$catname" >/dev/null
    cp -f "$work/out/$catname" "$drivers_dir/$name/$catname"
    set +e
    vout=$(osslsigncode verify -catalog "$drivers_dir/$name/$catname" -in "$drivers_dir/$name/$bin" 2>&1)
    set -e
    print -r -- "$vout" | grep -Fq "File is signed in catalog:" || {
        print -u2 "ERROR: Catalog verification failed for $name ($catname):"
        print -u2 "$vout"
        exit 4
    }
    print "  VERIFIED CATALOG: $name/$catname"
}

local_pfx="$drivers_dir/cert/aurora-j514s-test.pfx"
hal_pfx="$wdk_certs/OEM_HAL_Extension_Test_Cert_2017.pfx"

for drv in AppleNvme AppleSerial AppleSmcGpio AppleSmcBattery AppleSmcButtons AppleSmcSensors AppleKbdBacklight AppleMtpHid AppleAopSensors AppleTypeC; do
    sign_and_install "$drv" "${drv}.cat" "${drv}.sys" "$local_pfx" ""
done
sign_and_install "aic-hal" "HalExtAppleInterruptController.cat" "HalExtAppleInterruptController.dll" "$hal_pfx" ""

print "All 11 driver catalogs generated, signed, and verified!"
