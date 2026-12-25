#!/bin/zsh
# SPDX-License-Identifier: MIT
# Build a guarded offline native-AIC HAL candidate installer WinPE image.
set -euo pipefail

script_dir=${0:A:h}
project_dir=${script_dir:h}
base_wim=${BASE_WINPE_WIM:-$project_dir/build/j414s-aic-hal-recovery-winpe-v17/boot.wim}
base_ramdisk=${BASE_WINPE_RAMDISK:-$project_dir/build/j414s-aic-hal-recovery-winpe-v17/j414s-aic-hal-recovery-winpe-v17.img}
setup_tree=${WINDOWS_SETUP_TREE:?set WINDOWS_SETUP_TREE}
windows_install_wim=${WINDOWS_INSTALL_WIM:-$setup_tree/sources/install.wim}
candidate_hal=${CANDIDATE_HAL:-$project_dir/build/aic-hal-timer-priority-v1/signed/HalExtAppleInterruptController.dll}
candidate_sha256=${CANDIDATE_HAL_SHA256:-0881a475fa0ed3bd74166ba63f479dcbc0f7c702563bbea688ef8cbbd0bb5083}
candidate_package=${CANDIDATE_HAL_PACKAGE:-$project_dir/build/aic-hal-timer-priority-package-v1/package}
candidate_package_inf_sha256=${CANDIDATE_HAL_PACKAGE_INF_SHA256:-6a6f17c60aecde1788bb676b1984145149a694ffec450e83e892239d9d43cbdf}
candidate_package_cat_sha256=${CANDIDATE_HAL_PACKAGE_CAT_SHA256:-2aa4668fda5710ee1a530a568b4d3cef39b1d0af7c9d42c8c88a6d0fe0d618ea}
candidate_package_tag=${CANDIDATE_HAL_PACKAGE_TAG:-${candidate_package:h}/NTASI-AIC-HAL-PACKAGE.TAG}
expected_current_sha256=${EXPECTED_CURRENT_HAL_SHA256:-dde98eab33f81acdecaabe0be9a5a1ebdbf99b28e0ca5784fe43908f96b23655}
recovery_hal=${RECOVERY_HAL:-$project_dir/build/j414s-aic-hal-recovery-winpe-v1/wim-readback/recovery/HalExtAppleInterruptController.dll}
recovery_sha256=${RECOVERY_HAL_SHA256:-1f4ff36aa2594b01f95ba127ab4b6d5d0d261e7bbe83233f5f38a242bedd4d35}
recovery_certs=${RECOVERY_CERT_DIR:-$project_dir/build/apple-nvme-internal-boot-stage-v6-0.23.0.0/certs}
hal_cert=${HAL_EXTENSION_CERT:?set HAL_EXTENSION_CERT}
readgate=${RECOVERY_READGATE:-$project_dir/build/j414s-aic-hal-recovery-winpe-v14/wim-readback/readgate/aurora-readgate.exe}
readgate_sha256=${RECOVERY_READGATE_SHA256:-0d8d978010c6d66260c1b464975e902781082c15146468a30bf3736ba620f73f}
output=${1:-$project_dir/build/j414s-aic-hal-timer-priority-install-winpe-v1}
output=${output:A}
boot_wim=$output/boot.wim
ramdisk=$output/${output:t}.img
action=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-candidate-install.cmd
hold=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-recovery-hold
shell=$project_dir/integration/hardware/m2-pro/ans-nvme/aic-hal-candidate-winpeshl.ini
signer=${OSSLSIGNCODE:-$(command -v osslsigncode || true)}

required=(
    "$base_wim" "$base_ramdisk" "$setup_tree/efi/boot/bootaa64.efi"
    "$setup_tree/efi/microsoft/boot/bcd" "$setup_tree/boot/boot.sdi"
    "$windows_install_wim" "$candidate_hal" "$recovery_hal" "$readgate"
    "$candidate_package/HalExtAppleInterruptController.dll"
    "$candidate_package/HalExtAppleInterruptController.inf"
    "$candidate_package/HalExtAppleInterruptController.cat"
    "$candidate_package_tag"
    "$recovery_certs/OEM_Root_CA_2017.cer"
    "$recovery_certs/OEM_Intermediate_Cert_2017.cer"
    "$recovery_certs/OEM_Test_Cert_2017.cer" "$hal_cert"
    "$action" "$hold" "$shell" "$script_dir/build-winpe-fat-ramdisk.sh"
)
for input in $required; do
    [[ -f $input ]] || { print -u2 "missing candidate input: $input"; exit 2; }
done
[[ ! -e $output ]] || { print -u2 "refusing to overwrite candidate output: $output"; exit 2; }
for command_name in wimlib-imagex hivexsh shasum python3 hdiutil; do
    command -v $command_name >/dev/null || { print -u2 "$command_name is required"; exit 2; }
done
[[ -n $signer && -x $signer ]] || { print -u2 'missing osslsigncode'; exit 2; }

[[ $(shasum -a 256 "$base_wim" | awk '{print $1}') == \
    b805147fc751475744cfb1563cf744c5c503e7153393cae48fc2dfc98ebb5792 ]] || {
    print -u2 'base WinPE WIM is not the hardware-proven image'; exit 3
}
[[ $(shasum -a 256 "$base_ramdisk" | awk '{print $1}') == \
    9a8ec5c3fa52a855b643342b431e0aefc900d3508070a58c32c1ff8febf8664e ]] || {
    print -u2 'base WinPE RAM disk is not the hardware-proven image'; exit 3
}
[[ $(shasum -a 256 "$candidate_hal" | awk '{print $1}') == $candidate_sha256 ]] || {
    print -u2 'candidate HAL does not match the pinned signed artifact'; exit 3
}
cmp -s "$candidate_hal" "$candidate_package/HalExtAppleInterruptController.dll" || {
    print -u2 'DriverStore package does not contain the exact candidate HAL'; exit 3
}
[[ $(shasum -a 256 "$candidate_package/HalExtAppleInterruptController.inf" | awk '{print $1}') == \
    $candidate_package_inf_sha256 ]] || {
    print -u2 'candidate HAL package INF is not pinned'; exit 3
}
[[ $(shasum -a 256 "$candidate_package/HalExtAppleInterruptController.cat" | awk '{print $1}') == \
    $candidate_package_cat_sha256 ]] || {
    print -u2 'candidate HAL package catalog is not pinned'; exit 3
}
[[ $(shasum -a 256 "$recovery_hal" | awk '{print $1}') == $recovery_sha256 ]] || {
    print -u2 'recovery HAL is not the known-good baseline'; exit 3
}
[[ $(shasum -a 256 "$readgate" | awk '{print $1}') == $readgate_sha256 ]] || {
    print -u2 'read gate does not match the pinned hardware-proven binary'; exit 3
}
grep -Fq "set \"CANDIDATE_SHA=$candidate_sha256\"" "$action" || {
    print -u2 'candidate action does not pin the selected HAL'; exit 3
}
grep -Fq "set \"EXPECTED_CURRENT_SHA=$expected_current_sha256\"" "$action" || {
    print -u2 'candidate action does not pin the expected target preimage'; exit 3
}
grep -Fq "set \"BASELINE_SHA=$recovery_sha256\"" "$action" || {
    print -u2 'candidate action does not pin the selected rollback HAL'; exit 3
}

# OpenSSL rejects the WDK's legacy test root because it omits modern CA basic
# constraints. Verify the embedded signer and Authenticode content digest
# without treating that known policy mismatch as a signature-integrity error.
set +e
signature_output=$($signer verify -in "$candidate_hal" 2>&1)
set -e
print -r -- "$signature_output" | grep -Fq \
    'Subject: CN=Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)' || {
    print -u2 'candidate HAL has the wrong embedded signer'; exit 3
}
current_digest=$(print -r -- "$signature_output" | awk \
    '/Current message digest/ { print $NF; exit }')
calculated_digest=$(print -r -- "$signature_output" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $current_digest && $current_digest == $calculated_digest ]] || {
    print -u2 'candidate HAL Authenticode digest mismatch'; exit 3
}
set +e
catalog_output=$($signer verify \
    -catalog "$candidate_package/HalExtAppleInterruptController.cat" \
    -in "$candidate_package/HalExtAppleInterruptController.dll" 2>&1)
set -e
print -r -- "$catalog_output" | grep -Fq \
    'Subject: CN=Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)' || {
    print -u2 'candidate HAL package catalog has the wrong signer'; exit 3
}
print -r -- "$catalog_output" | grep -Fq \
    "File is signed in catalog: $candidate_package/HalExtAppleInterruptController.cat" || {
    print -u2 'candidate HAL is not covered by its package catalog'; exit 3
}
catalog_current_digest=$(print -r -- "$catalog_output" | awk \
    '/Current message digest/ { print $NF; exit }')
catalog_calculated_digest=$(print -r -- "$catalog_output" | awk \
    '/Calculated message digest/ { print $NF; exit }')
[[ -n $catalog_current_digest && $catalog_current_digest == $catalog_calculated_digest ]] || {
    print -u2 'candidate HAL package catalog member digest mismatch'; exit 3
}

(
    cd "$project_dir"
    NTASI_AIC_HAL_ARTIFACT="$candidate_hal" python3 -m unittest -v \
        tests.test_aic_hal_hardware_contract tests.test_native_aic_contract
)
sh "$project_dir/drivers/AppleAic/tests/run-host-tests.sh"

mkdir -p "$output/runtime" "$output/candidate" "$output/candidate-package" \
    "$output/recovery" "$output/readgate" "$output/certs"

# Extract and pin the BCD from the same RAM disk that loaded AppleNvme and
# found the internal J414s ANS disk during hardware recovery.
bcd_device=
ramdisk_device=
cleanup_bcd_mount() {
    [[ -z $bcd_device ]] || hdiutil detach "$bcd_device" >/dev/null 2>&1 || true
    [[ -z $ramdisk_device ]] || hdiutil detach "$ramdisk_device" >/dev/null 2>&1 || true
}
trap cleanup_bcd_mount EXIT
bcd_plist=$output/runtime/base-ramdisk-attach.plist
hdiutil attach -readonly -nobrowse -plist "$base_ramdisk" > "$bcd_plist"
IFS=$'\t' read -r bcd_device bcd_mount < <(
    python3 - "$bcd_plist" <<'PY'
import plistlib
from pathlib import Path
import sys

entities = plistlib.loads(Path(sys.argv[1]).read_bytes()).get("system-entities", [])
devices = [item.get("dev-entry") for item in entities
           if item.get("content-hint") == "GUID_partition_scheme"]
mounts = [item.get("mount-point") for item in entities if item.get("mount-point")]
if len(devices) != 1 or len(mounts) != 1:
    raise SystemExit(f"expected one GPT device and one mounted volume, got {devices!r} {mounts!r}")
print(f"{devices[0]}\t{mounts[0]}")
PY
)
[[ -n $bcd_device && -n $bcd_mount ]] || {
    print -u2 'failed to mount the proven WinPE RAM disk'; exit 2
}
candidate_bcd=$output/runtime/boot-bcd
cp -c "$bcd_mount/efi/microsoft/boot/bcd" "$candidate_bcd"
hdiutil detach "$bcd_device" >/dev/null
bcd_device=
[[ $(shasum -a 256 "$candidate_bcd" | awk '{print $1}') == \
    dd15841b4a1018f5412334ceb30964341b9ddbf4f94934a6a9be963ab9612be7 ]] || {
    print -u2 'candidate WinPE BCD is not the hardware-proven v11 BCD'; exit 3
}

cp -c "$base_wim" "$boot_wim"

# Boot this recovery environment through the exact same candidate HAL that it
# is about to install offline.  The base WIM intentionally has no Apple AIC
# OSEDB binding, so merely carrying the DLL as a payload would leave WinPE on
# its fallback interrupt path.  Bind the signed candidate into the boot image
# and verify the offline hive before adding either file to the WIM.
wimlib-imagex extract "$boot_wim" 2 Windows/System32/config/SYSTEM \
    --preserve-dir-structure --dest-dir="$output/runtime" >/dev/null
system_hive=$output/runtime/Windows/System32/config/SYSTEM
if printf 'cd \\ControlSet001\\Control\\OSExtensionDatabase\\VEN_APPL&DEV_0008\nquit\n' | \
    hivexsh "$system_hive" >/dev/null 2>&1; then
    print -u2 'base WinPE unexpectedly already contains the Apple AIC OSEDB key'
    exit 3
fi
hive_commands=$output/runtime/bind-aic-halext.hivex
{
    print -r -- 'cd \ControlSet001\Control\OSExtensionDatabase'
    print -r -- 'add VEN_APPL&DEV_0008'
    print -r -- 'cd VEN_APPL&DEV_0008'
    print -r -- 'setval 1'
    print -r -- 'HALExtension'
    print -r -- 'string:HalExtAppleInterruptController.dll'
    print -r -- 'commit'
    print -r -- 'quit'
} >"$hive_commands"
hivexsh -w -f "$hive_commands" "$system_hive"
hive_binding=$(printf 'cd \\ControlSet001\\Control\\OSExtensionDatabase\\VEN_APPL&DEV_0008\nlsval HALExtension\nquit\n' | \
    hivexsh "$system_hive")
[[ $hive_binding == 'HalExtAppleInterruptController.dll' ]] || {
    print -u2 "candidate WinPE OSEDB readback mismatch: $hive_binding"; exit 3
}

perl -pe 's/\r?\n/\r\n/g' "$action" \
    > "$output/runtime/aic-hal-candidate-install.cmd"
perl -pe 's/\r?\n/\r\n/g' "$shell" > "$output/runtime/winpeshl.ini"
wimlib-imagex extract "$windows_install_wim" 1 Windows/System32/certutil.exe \
    --preserve-dir-structure --dest-dir="$output/tool-extract" >/dev/null
cp -c "$output/tool-extract/Windows/System32/certutil.exe" "$output/runtime/certutil.exe"
cp -c "$candidate_hal" "$output/candidate/HalExtAppleInterruptController.dll"
cp -c "$candidate_package/HalExtAppleInterruptController.dll" \
    "$candidate_package/HalExtAppleInterruptController.inf" \
    "$candidate_package/HalExtAppleInterruptController.cat" \
    "$output/candidate-package/"
cp -c "$candidate_package_tag" "$output/candidate-package/NTASI-AIC-HAL-PACKAGE.TAG"
cp -c "$recovery_hal" "$output/recovery/HalExtAppleInterruptController.dll"
cp -c "$hold" "$output/recovery/HOLD"
cp -c "$readgate" "$output/readgate/aurora-readgate.exe"
cp -c "$recovery_certs"/OEM_Root_CA_2017.cer \
    "$recovery_certs"/OEM_Intermediate_Cert_2017.cer \
    "$recovery_certs"/OEM_Test_Cert_2017.cer "$output/certs/"
cp -c "$hal_cert" "$output/certs/OEM_HAL_Extension_Test_Cert_2017.cer"
manifest=$output/runtime/NTASI-AIC-CANDIDATE.TAG
{
    print 'build=native-aic-live-canary-v2'
    print "candidate_sha256=$candidate_sha256"
    print "candidate_package_inf_sha256=$candidate_package_inf_sha256"
    print "candidate_package_cat_sha256=$candidate_package_cat_sha256"
    print "expected_current_sha256=$expected_current_sha256"
    print "baseline_sha256=$recovery_sha256"
    print "readgate_sha256=$readgate_sha256"
} > "$manifest"

wim_commands=$output/wim-update.txt
{
    print -r -- "add '$candidate_hal' '\\Windows\\System32\\HalExtAppleInterruptController.dll'"
    print -r -- "add '$system_hive' '\\Windows\\System32\\config\\SYSTEM'"
    print -r -- "add '$output/runtime/aic-hal-candidate-install.cmd' '\\Windows\\System32\\aic-hal-candidate-install.cmd'"
    print -r -- "add '$output/runtime/winpeshl.ini' '\\Windows\\System32\\winpeshl.ini'"
    print -r -- "add '$output/runtime/certutil.exe' '\\Windows\\System32\\certutil.exe'"
    print -r -- "add '$manifest' '\\NTASI-AIC-CANDIDATE.TAG'"
    print -r -- "add '$output/candidate' '\\candidate'"
    print -r -- "add '$output/candidate-package' '\\candidate-package'"
    print -r -- "add '$output/recovery' '\\recovery'"
    print -r -- "add '$output/readgate' '\\readgate'"
    print -r -- "add '$output/certs' '\\certs'"
} > "$wim_commands"
wimlib-imagex update "$boot_wim" 2 --check < "$wim_commands" >/dev/null
wimlib-imagex verify "$boot_wim" > "$output/wim-verify.txt"

verify=$output/wim-readback
mkdir -p "$verify"
wimlib-imagex extract "$boot_wim" 2 \
    Windows/System32/HalExtAppleInterruptController.dll \
    Windows/System32/config/SYSTEM \
    Windows/System32/aic-hal-candidate-install.cmd \
    Windows/System32/winpeshl.ini Windows/System32/certutil.exe \
    NTASI-AIC-CANDIDATE.TAG \
    candidate/HalExtAppleInterruptController.dll \
    candidate-package/HalExtAppleInterruptController.dll \
    candidate-package/HalExtAppleInterruptController.inf \
    candidate-package/HalExtAppleInterruptController.cat \
    candidate-package/NTASI-AIC-HAL-PACKAGE.TAG \
    recovery/HalExtAppleInterruptController.dll recovery/HOLD \
    readgate/aurora-readgate.exe \
    certs/OEM_Root_CA_2017.cer certs/OEM_Intermediate_Cert_2017.cer \
    certs/OEM_Test_Cert_2017.cer \
    certs/OEM_HAL_Extension_Test_Cert_2017.cer \
    --preserve-dir-structure --dest-dir="$verify" >/dev/null
cmp -s "$verify/Windows/System32/aic-hal-candidate-install.cmd" \
    "$output/runtime/aic-hal-candidate-install.cmd"
cmp -s "$verify/Windows/System32/HalExtAppleInterruptController.dll" "$candidate_hal"
cmp -s "$verify/Windows/System32/config/SYSTEM" "$system_hive"
readback_hive_binding=$(printf 'cd \\ControlSet001\\Control\\OSExtensionDatabase\\VEN_APPL&DEV_0008\nlsval HALExtension\nquit\n' | \
    hivexsh "$verify/Windows/System32/config/SYSTEM")
[[ $readback_hive_binding == "$hive_binding" ]] || {
    print -u2 'candidate WinPE OSEDB binding changed during WIM update'; exit 3
}
python3 - "$verify/Windows/System32/aic-hal-candidate-install.cmd" <<'PY'
from pathlib import Path
import sys

data = Path(sys.argv[1]).read_bytes()
if not data or data.count(b"\r\n") != data.count(b"\n"):
    raise SystemExit("candidate installer WIM readback is not canonical CRLF")
for label in (b":require_file\r\n", b":hash_file\r\n", b":done\r\n"):
    if label not in data:
        raise SystemExit(f"candidate installer WIM readback lacks {label!r}")
PY
cmp -s "$verify/Windows/System32/winpeshl.ini" "$output/runtime/winpeshl.ini"
cmp -s "$verify/Windows/System32/certutil.exe" "$output/runtime/certutil.exe"
cmp -s "$verify/NTASI-AIC-CANDIDATE.TAG" "$manifest"
cmp -s "$verify/candidate/HalExtAppleInterruptController.dll" "$candidate_hal"
cmp -s "$verify/candidate-package/HalExtAppleInterruptController.dll" \
    "$candidate_package/HalExtAppleInterruptController.dll"
cmp -s "$verify/candidate-package/HalExtAppleInterruptController.inf" \
    "$candidate_package/HalExtAppleInterruptController.inf"
cmp -s "$verify/candidate-package/HalExtAppleInterruptController.cat" \
    "$candidate_package/HalExtAppleInterruptController.cat"
cmp -s "$verify/candidate-package/NTASI-AIC-HAL-PACKAGE.TAG" "$candidate_package_tag"
cmp -s "$verify/recovery/HalExtAppleInterruptController.dll" "$recovery_hal"
cmp -s "$verify/recovery/HOLD" "$hold"
cmp -s "$verify/readgate/aurora-readgate.exe" "$readgate"
cmp -s "$verify/certs/OEM_Root_CA_2017.cer" "$recovery_certs/OEM_Root_CA_2017.cer"
cmp -s "$verify/certs/OEM_Intermediate_Cert_2017.cer" "$recovery_certs/OEM_Intermediate_Cert_2017.cer"
cmp -s "$verify/certs/OEM_Test_Cert_2017.cer" "$recovery_certs/OEM_Test_Cert_2017.cer"
cmp -s "$verify/certs/OEM_HAL_Extension_Test_Cert_2017.cer" "$hal_cert"
[[ $(shasum -a 256 "$verify/candidate/HalExtAppleInterruptController.dll" | awk '{print $1}') == $candidate_sha256 ]]
[[ $(shasum -a 256 "$verify/candidate-package/HalExtAppleInterruptController.inf" | awk '{print $1}') == $candidate_package_inf_sha256 ]]
[[ $(shasum -a 256 "$verify/candidate-package/HalExtAppleInterruptController.cat" | awk '{print $1}') == $candidate_package_cat_sha256 ]]
[[ $(shasum -a 256 "$verify/recovery/HalExtAppleInterruptController.dll" | awk '{print $1}') == $recovery_sha256 ]]
[[ $(shasum -a 256 "$verify/readgate/aurora-readgate.exe" | awk '{print $1}') == $readgate_sha256 ]]

WINDOWS_SETUP_TREE="$setup_tree" WINPE_BOOT_BCD="$candidate_bcd" \
    "$script_dir/build-winpe-fat-ramdisk.sh" "$boot_wim" "$ramdisk" >/dev/null

# Read the completed GPT/FAT image back, rather than trusting the staging tree
# that produced it. The exact WIM and pinned BCD must be present at the paths
# consumed by Windows Boot Manager and Mu's RAM-disk helper.
ramdisk_plist=$output/runtime/candidate-ramdisk-attach.plist
hdiutil attach -readonly -nobrowse -plist "$ramdisk" > "$ramdisk_plist"
IFS=$'\t' read -r ramdisk_device ramdisk_mount < <(
    python3 - "$ramdisk_plist" <<'PY'
import plistlib
from pathlib import Path
import sys

entities = plistlib.loads(Path(sys.argv[1]).read_bytes()).get("system-entities", [])
devices = [item.get("dev-entry") for item in entities
           if item.get("content-hint") == "GUID_partition_scheme"]
mounts = [item.get("mount-point") for item in entities if item.get("mount-point")]
if len(devices) != 1 or len(mounts) != 1:
    raise SystemExit(f"expected one GPT device and one mounted volume, got {devices!r} {mounts!r}")
print(f"{devices[0]}\t{mounts[0]}")
PY
)
cmp -s "$ramdisk_mount/sources/boot.wim" "$boot_wim"
cmp -s "$ramdisk_mount/efi/microsoft/boot/bcd" "$candidate_bcd"
cmp -s "$ramdisk_mount/efi/microsoft/boot/bootmgfw.efi" \
    "$ramdisk_mount/efi/boot/bootaa64.efi"
hdiutil detach "$ramdisk_device" >/dev/null
ramdisk_device=
print "J414s guarded AIC HAL candidate WinPE ready: $ramdisk"
shasum -a 256 "$ramdisk" "$boot_wim" "$candidate_hal" "$recovery_hal"
