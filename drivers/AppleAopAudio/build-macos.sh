#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Cross-build AppleAopAudio.sys for ARM64 on macOS with clang-cl + lld-link
# against the pinned WDK.  Same shape as ../AppleMcaAudio/build-macos.sh, with
# two additions:
#   - the ACX 1.1 class-extension headers and acxstub.lib;
#   - three sibling *Core.c units compiled straight in (AppleAscCore,
#     AppleRtkitCore, AppleAdmacCore), following the precedent by which
#     AppleMcaAudio compiles ../AppleI2c/AppleI2cCore.c.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-aop-audio}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_include=$wdk/Include/wdf/kmdf/1.33
acx_include=$wdk_include/km/acx/km/1.1
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64
acx_lib=$wdk_lib/acx/km/1.1

for required in "$compiler" "$linker" "$readobj" \
    "$wdf_lib/wdfdriverentry.lib" "$acx_lib/acxstub.lib" "$acx_include/acx.h"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim" /I "$wdf_include" /I "$acx_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
)
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /W4 /WX /kernel /GS-
    /guard:cf /Zl /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /clang:-Wno-unused-function
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DACX_VERSION_MAJOR=1 /DACX_VERSION_MINOR=1
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
    /DNTASI_SPKSAFE_OUTPUT_AUTHORISED=1
)
sources=(
    "$driver/AppleAopAudioCore.c"
    "$driver/AppleAopAfkCore.c"
    "$driver/AppleAopBootCore.c"
    "$driver/AppleAopCaptureCore.c"
    "$driver/AppleAopT8152Core.c"
    "$driver/AppleAopT8142Core.c"
    "$driver/AppleAopT8152Hw.c"
    "$driver/AppleAopT8152Acx.c"
    "$driver/AppleAopT6030Core.c"
    "$driver/AppleAopT6030Hw.c"
    "$driver/AppleAopT6030Acx.c"
    "$driver/AppleAopHw.c"
    "$driver/AppleAopAcx.c"
    "$driver/AppleAopAudio.c"
    "$driver/../AppleI2c/AppleI2cCore.c"
    "$driver/../AppleRtkit/AppleAscCore.c"
    "$driver/../AppleRtkit/AppleRtkitCore.c"
    "$driver/../AppleMcaAudio/AppleAdmacCore.c"
    "$driver/../AppleMcaAudio/AppleTas2764Core.c"
    "$driver/../AppleMcaAudio/AppleCs42l84Core.c"
    "$driver/../AppleMcaAudio/AppleSpeakerSafetyCore.c"
    "$driver/../AppleMcaAudio/AppleMcaSgv2Core.c"
)
objects=()
for source in $sources; do
    object=$out/${source:t:r}.obj
    "$compiler" $flags $includes "/Fo$object" -- "$source"
    objects+=("$object")
done

"$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
    /section:.data,RWP /section:.pdata,RP /entry:FxDriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleAopAudio.unsigned.sys" \
    "/pdb:$out/AppleAopAudio.pdb" $objects \
    "$acx_lib/acxstub.lib" \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/ksguid.lib" "$wdk_lib/bufferoverflowfastfailk.lib"

certs=${CERTS_ROOT:-$wdk/tools/certificates}
rm -f "$out/AppleAopAudio.sys"
if [[ -f "$certs/OEM_Test_Cert_2017.pfx" ]] && command -v osslsigncode >/dev/null 2>&1; then
    osslsigncode sign \
        -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" \
        -pass "" \
        -ac "$certs/OEM_Intermediate_Cert_2017.cer" \
        -h sha256 \
        -n "Aurora AppleAopAudio Driver" \
        -in "$out/AppleAopAudio.unsigned.sys" \
        -out "$out/AppleAopAudio.sys"
    rm -f "$out/AppleAopAudio.unsigned.sys"
else
    mv "$out/AppleAopAudio.unsigned.sys" "$out/AppleAopAudio.sys"
fi

# DriverVer is generated, never literal. See the block comment above DriverVer
# in AppleAopAudio.inx: an unchanged DriverVer makes pnputil/dism silently keep
# the OLD driver-store package, so the machine gets tested against a binary
# nobody believes is running. Monotonic by construction -- field 3 is days since
# 2026-01-01, field 4 is minutes since midnight, both well inside the 65535
# limit Windows imposes on each field.
driver_date=$(date -u +%m/%d/%Y)
epoch_2026=$(date -u -j -f %Y-%m-%d 2026-01-01 +%s 2>/dev/null || date -u -d 2026-01-01 +%s)
epoch_days=$(( ( $(date -u +%s) - epoch_2026 ) / 86400 ))
minute_of_day=$(( 10#$(date -u +%H) * 60 + 10#$(date -u +%M) ))
driver_ver="${driver_date},0.1.${epoch_days}.${minute_of_day}"
(( epoch_days >= 0 && epoch_days <= 65535 && minute_of_day <= 65535 )) || {
    print -u2 "generated DriverVer is out of range: $driver_ver"; exit 3
}
# [$] rather than \$ -- a trailing \$ is an end-of-line ANCHOR in sed BRE, not a
# literal dollar, so the naive form silently matches nothing.
sed -e 's/\$ARCH\$/arm64/g' -e "s|[\$]DRIVERVER[\$]|$driver_ver|g" \
    "$driver/AppleAopAudio.inx" > "$out/AppleAopAudio.inf"
grep -q '^DriverVer = [0-9]' "$out/AppleAopAudio.inf" || {
    print -u2 'DriverVer substitution failed; the INF would be rejected'; exit 3
}
headers=$("$readobj" --file-headers --coff-imports "$out/AppleAopAudio.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* &&
   $headers == *"Name: WDFLDR.SYS"* ]] || {
    print -u2 "AppleAopAudio architecture or KMDF import is invalid"
    exit 3
}
shasum -a 256 "$out/AppleAopAudio.sys" "$out/AppleAopAudio.pdb" \
    "$out/AppleAopAudio.inf" > "$out/SHA256SUMS.txt"
print "AppleAopAudio ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
