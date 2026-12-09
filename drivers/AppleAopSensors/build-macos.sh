#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleAopSensors.sys (KMDF + VHF) for ARM64 Windows on macOS.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=${CERTS_ROOT:-$wdk/tools/certificates}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-$(command -v lld-link || echo /opt/homebrew/opt/lld/bin/lld-link)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-aop-sensors}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" \
    "$wdf_lib/wdfdriverentry.lib" "$sdk_include/shared/vhf.h" \
    "$wdk_lib/vhfkm.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim" /I "$wdf_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
    /I "$project_dir/common/adt"
)
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /O2 /Z7 /W4 /WX /kernel /GS-
    /guard:cf /Zl /clang:-mgeneral-regs-only
    /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /clang:-Wno-unused-function /clang:-Wno-microsoft-include
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE /DPOOL_NX_OPTIN=1
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)

sources=(
    "$driver/AppleAopSensorsHid.c"
    "$driver/AppleAopSensors.c"
)
objects=()
for source in $sources; do
    object=$out/${source:t:r}.obj
    "$compiler" $flags $includes "/Fo$object" -- "$source"
    objects+=("$object")
done

"$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no /integritycheck \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
    /section:.data,RWP /section:.pdata,RP /entry:FxDriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleAopSensors.unsigned.sys" \
    "/pdb:$out/AppleAopSensors.pdb" $objects \
    "$wdk_lib/vhfkm.lib" \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

rm -f "$out/AppleAopSensors.sys"
if [[ -f "$certs/OEM_Test_Cert_2017.pfx" ]] && command -v osslsigncode >/dev/null 2>&1; then
    osslsigncode sign \
        -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" \
        -pass "" \
        -ac "$certs/OEM_Intermediate_Cert_2017.cer" \
        -h sha256 \
        -n "Aurora AppleAopSensors Driver" \
        -in "$out/AppleAopSensors.unsigned.sys" \
        -out "$out/AppleAopSensors.sys"
    rm -f "$out/AppleAopSensors.unsigned.sys"
else
    mv "$out/AppleAopSensors.unsigned.sys" "$out/AppleAopSensors.sys"
fi

driver_date=$(date -u +%m/%d/%Y)
epoch_days=$(( ( $(date -u +%s) - $(date -u -j -f %Y-%m-%d 2026-01-01 +%s) ) / 86400 ))
minute_of_day=$(( 10#$(date -u +%H) * 60 + 10#$(date -u +%M) ))
driver_ver="${driver_date},1.0.${epoch_days}.${minute_of_day}"
(( epoch_days >= 0 && epoch_days <= 65535 && minute_of_day <= 65535 )) || {
    print -u2 "generated DriverVer is out of range: $driver_ver"; exit 3
}
sed -e 's/\$ARCH\$/arm64/g' -e "s|[\$]DRIVERVER[\$]|$driver_ver|g" \
    "$driver/AppleAopSensors.inx" > "$out/AppleAopSensors.inf"
grep -qE '^DriverVer[[:space:]]*=[[:space:]]*[0-9]' "$out/AppleAopSensors.inf" || {
    print -u2 'DriverVer substitution failed; the INF would be rejected'; exit 3
}
headers=$("$readobj" --file-headers --coff-imports "$out/AppleAopSensors.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* &&
   $headers == *"Name: WDFLDR.SYS"* ]] || {
    print -u2 "AppleAopSensors architecture or KMDF import is invalid"
    exit 3
}
grep -q 'VHFK' "$out/AppleAopSensors.sys" || {
    print -u2 "AppleAopSensors missing vhfkm.lib"
    exit 3
}
shasum -a 256 "$out/AppleAopSensors.sys" "$out/AppleAopSensors.pdb" \
    "$out/AppleAopSensors.inf" > "$out/SHA256SUMS.txt"
print "AppleAopSensors ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
