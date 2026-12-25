#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build a signed ARM64 DriverStore package around an exact signed HAL DLL.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE}
candidate=${CANDIDATE_HAL:-$project_dir/build/aic-hal-timer-priority-v1/signed/HalExtAppleInterruptController.dll}
candidate_sha256=${CANDIDATE_HAL_SHA256:-0881a475fa0ed3bd74166ba63f479dcbc0f7c702563bbea688ef8cbbd0bb5083}
driver_version=${AIC_HAL_DRIVER_VERSION:-08/05/2026,1.0.0.6}
output=${1:-$project_dir/build/aic-hal-timer-priority-package-v1}
output=${output:A}
stage_image=${output}.dmg
qemu=${QEMU:-$asahi_root/build/qemu-aic2/qemu-system-aarch64}
firmware=${UEFI_CODE:-$asahi_root/build/vm/hvf-native-gic-smoke/firmware/edk2-aarch64-code.fd}
setup_tree=${WINDOWS_SETUP_TREE:-$asahi_root/build/vm/hvf-aic3-driver/iso-tree}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
startnet=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-catalog-startnet.cmd
winpeshl=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-catalog-winpeshl.ini
catalog_action=$project_dir/integration/hardware/m2-pro/ans-nvme/make-aic-hal-catalog.cmd
source_inf=$project_dir/drivers/AicHal/HalExtAppleInterruptController.inf
source_cdf=$project_dir/drivers/AicHal/HalExtAppleInterruptController.cdf
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}
timeout_seconds=${QEMU_TIMEOUT_SECONDS:-240}

required=(
    "$candidate" "$qemu" "$firmware" "$setup_tree/sources/boot.wim"
    "$setup_tree/efi/microsoft/boot/efisys_noprompt.bin"
    "$wdk/tools/certificates/OEM_HAL_Extension_Test_Cert_2017.pfx"
    "$wdk/tools/certificates/OEM_Intermediate_Cert_2017.cer"
    "$sdk/bin/10.0.26100.0/arm64/makecat.exe"
    "$startnet" "$winpeshl" "$catalog_action" "$source_inf" "$source_cdf"
)
for input in $required; do
    [[ -f $input ]] || { print -u2 "missing HAL package input: $input"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }
for command_name in wimlib-imagex xorriso hdiutil diskutil shasum; do
    command -v $command_name >/dev/null || { print -u2 "missing command: $command_name"; exit 2; }
done
[[ $timeout_seconds == <1-> ]] || { print -u2 'QEMU_TIMEOUT_SECONDS must be positive'; exit 2; }
[[ ! -e $output && ! -e $stage_image ]] || {
    print -u2 "refusing to overwrite HAL package output: $output or $stage_image"; exit 2
}
[[ $(shasum -a 256 "$candidate" | awk '{print $1}') == $candidate_sha256 ]] || {
    print -u2 'candidate HAL does not match the pinned hardware-canary artifact'; exit 3
}

work=$(mktemp -d "${TMPDIR:-/tmp}/aurora-aic-hal-package.XXXXXX")
mounted=0
device=
qemu_pid=
cleanup() {
    if [[ -n $qemu_pid ]] && kill -0 "$qemu_pid" >/dev/null 2>&1; then
        kill -TERM "$qemu_pid" >/dev/null 2>&1 || true
        wait "$qemu_pid" >/dev/null 2>&1 || true
    fi
    if (( mounted )); then
        diskutil unmountDisk "$device" >/dev/null 2>&1 || true
    fi
    if [[ -n $device ]]; then
        diskutil eject "$device" >/dev/null 2>&1 || true
    fi
    [[ -d $work ]] && rm -rf "$work"
}
trap cleanup EXIT HUP INT TERM

mkdir -p "$output/package" "$output/makecat" "$output/results"
cp -c "$candidate" "$output/package/HalExtAppleInterruptController.dll"
cp -c "$source_inf" "$output/package/HalExtAppleInterruptController.inf"
cp -c "$source_cdf" "$output/package/HalExtAppleInterruptController.cdf"
AIC_HAL_PACKAGE_DRIVER_VERSION=$driver_version perl -0pi -e \
    's/^DriverVer=.*$/DriverVer=$ENV{AIC_HAL_PACKAGE_DRIVER_VERSION}/m' \
    "$output/package/HalExtAppleInterruptController.inf"
grep -Fxq "DriverVer=$driver_version" \
    "$output/package/HalExtAppleInterruptController.inf" || {
    print -u2 'failed to stamp candidate HAL package DriverVer'; exit 3
}
cp -c "$sdk/bin/10.0.26100.0/arm64/makecat.exe" "$output/makecat/"
cp -c "$catalog_action" "$output/make-aic-hal-catalog.cmd"
{
    print 'build=native-aic-timer-priority-v1-driverstore-package'
    print "candidate_sha256=$candidate_sha256"
    print "driver_version=$driver_version"
} > "$output/NTASI-AIC-HAL-PACKAGE.TAG"

hdiutil create -size 64m -fs MS-DOS -volname NTASI_AIC_HAL \
    -layout NONE -ov "$stage_image" >/dev/null
attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
[[ -n $device ]] || { print -u2 'failed to resolve HAL package stage device'; exit 3; }
mounted=1
mount_point=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { mount = $NF } END { print mount }')
[[ -d $mount_point ]] || { print -u2 'HAL package stage did not mount'; exit 3; }
COPYFILE_DISABLE=1 cp -R "$output/." "$mount_point/"
/usr/sbin/dot_clean -m "$mount_point"
sync
diskutil unmountDisk "$device" >/dev/null
mounted=0
diskutil eject "$device" >/dev/null
device=

cp -cR "$setup_tree" "$work/setup"
chmod -R u+w "$work/setup"
rm -f "$work/setup/sources/install.wim"
{
    print -r -- "add '$startnet' '\\Windows\\System32\\ntasi-aic-hal-catalog.cmd'"
    print -r -- "add '$winpeshl' '\\Windows\\System32\\winpeshl.ini'"
} | wimlib-imagex update "$work/setup/sources/boot.wim" 2 --check >/dev/null
xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -J -joliet-long -R \
    -volid NTASI_AIC_HAL_CAT -eltorito-alt-boot \
    -e efi/microsoft/boot/efisys_noprompt.bin -no-emul-boot \
    -o "$work/catalog-winpe.iso" "$work/setup" >/dev/null 2>&1

set +e
"$qemu" -machine virt,gic-version=3,its=off -accel hvf -cpu host \
    -smp 4 -m 4G -bios "$firmware" -device ramfb \
    -device qemu-xhci,id=xhci \
    -drive "if=none,id=stage,format=raw,file=$stage_image,cache=unsafe" \
    -device usb-storage,drive=stage,removable=on \
    -drive "if=none,id=setup,format=raw,file=$work/catalog-winpe.iso,readonly=on" \
    -device usb-storage,drive=setup,removable=on,bootindex=1 \
    -nic none -serial "file:$work/serial.log" -display none -no-reboot &
qemu_pid=$!
deadline=$(( SECONDS + timeout_seconds ))
timed_out=0
while kill -0 "$qemu_pid" >/dev/null 2>&1; do
    if (( SECONDS >= deadline )); then
        timed_out=1
        kill -TERM "$qemu_pid" >/dev/null 2>&1 || true
        break
    fi
    sleep 2
done
wait "$qemu_pid"
qemu_status=$?
qemu_pid=
set -e
if (( timed_out || qemu_status != 0 )); then
    cp -f "$work/serial.log" "$project_dir/build/aic-hal-catalog-last-serial.log" 2>/dev/null || true
    print -u2 "HAL catalog WinPE failed; serial log: $project_dir/build/aic-hal-catalog-last-serial.log"
    exit 3
fi

attach_output=$(hdiutil attach -nobrowse "$stage_image")
device=$(print -r -- "$attach_output" | awk 'NR == 1 { print $1 }')
[[ -n $device ]] || { print -u2 'failed to reopen HAL package stage'; exit 3; }
mounted=1
mount_point=$(print -r -- "$attach_output" | awk -F '\t' \
    'NF >= 3 && $NF ~ /^\/Volumes\// { mount = $NF } END { print mount }')
[[ -f "$mount_point/results/catalog-winpe.result" ]] || {
    print -u2 'catalog WinPE did not write its result'; exit 3
}
catalog_result=$(tr -d '\r\n[:space:]' < "$mount_point/results/catalog-winpe.result")
[[ $catalog_result == 0 ]] || {
    print -u2 'HAL catalog generation failed'
    [[ -f "$mount_point/results/make-catalog.log" ]] && tail -80 "$mount_point/results/make-catalog.log" >&2
    exit 3
}
unsigned_catalog=$mount_point/package/HalExtAppleInterruptController.cat
[[ -f $unsigned_catalog ]] || { print -u2 'catalog WinPE did not create the HAL catalog'; exit 3; }
cp -c "$mount_point/results/catalog-winpe.result" \
    "$mount_point/results/make-catalog.log" "$output/results/"
"$signer" sign \
    -pkcs12 "$wdk/tools/certificates/OEM_HAL_Extension_Test_Cert_2017.pfx" \
    -pass '' -ac "$wdk/tools/certificates/OEM_Intermediate_Cert_2017.cer" \
    -h sha256 -n 'Aurora Silicon Apple AIC HAL-extension catalog' \
    -in "$unsigned_catalog" -out "$work/HalExtAppleInterruptController.cat" >/dev/null
mv "$work/HalExtAppleInterruptController.cat" "$unsigned_catalog"
cp -c "$unsigned_catalog" "$output/package/HalExtAppleInterruptController.cat"
sync
diskutil unmountDisk "$device" >/dev/null
mounted=0
diskutil eject "$device" >/dev/null
device=

set +e
verify_output=$("$signer" verify \
    -catalog "$output/package/HalExtAppleInterruptController.cat" \
    -in "$output/package/HalExtAppleInterruptController.dll" 2>&1)
set -e
print -r -- "$verify_output" | grep -Fq \
    'Subject: CN=Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)' || {
    print -u2 'HAL catalog has the wrong signer'; exit 4
}
print -r -- "$verify_output" | grep -Fq \
    "File is signed in catalog: $output/package/HalExtAppleInterruptController.cat" || {
    print -u2 'HAL DLL digest is absent from its catalog'; exit 4
}
current_digest=$(print -r -- "$verify_output" | awk \
    '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$verify_output" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'HAL catalog member digest mismatch'; exit 4
}

(cd "$output" && find . -type f ! -name SHA256SUMS.txt -print0 | \
    LC_ALL=C sort -z | xargs -0 shasum -a 256) > "$output/SHA256SUMS.txt"
print "Signed AIC HAL DriverStore package: $output/package"
shasum -a 256 "$output/package"/*
