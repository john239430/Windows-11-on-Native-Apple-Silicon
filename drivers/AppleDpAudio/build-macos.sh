#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-$(command -v lld-link || echo /opt/homebrew/opt/lld/bin/lld-link)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-dp-audio}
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
sed 's/\&##_variable/\&_variable/' "$wdk_include/km/wdm.h" > "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim" /I "$wdf_include" /I "$acx_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt"
    /I "$driver" /I "$project_dir/common/adt" /I "$project_dir/common/dcp"
    /I "$project_dir/drivers/AppleDcp" /I "$project_dir/drivers/AppleRtkit"
    /I "$project_dir/drivers/AppleSio"
)
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /O2 /W4 /WX /kernel /GS-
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
    /DACX_VERSION_MAJOR=1 /DACX_VERSION_MINOR=1
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$driver/AppleDpAdmacCore.c"
    "$driver/AppleDpAcx.c"
    "$driver/AppleDpSio.c"
    "$driver/AppleDpAudio.c"
    "$project_dir/drivers/AppleRtkit/AppleAscCore.c"
    "$project_dir/drivers/AppleRtkit/AppleRtkitCore.c"
    "$project_dir/drivers/AppleRtkit/AppleRtkitRuntimeCore.c"
    "$project_dir/drivers/AppleSio/AppleSioCore.c"
    "$project_dir/drivers/AppleSio/AppleSioDmaCore.c"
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
    /debug:full /timestamp:0 "/out:$out/AppleDpAudio.sys" \
    "/pdb:$out/AppleDpAudio.pdb" $objects \
    "$acx_lib/acxstub.lib" \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/ksguid.lib" "$wdk_lib/bufferoverflowfastfailk.lib"

cp "$driver/AppleDpAudio.inx" "$out/AppleDpAudio.inf"
shasum -a 256 "$out/AppleDpAudio.sys" "$out/AppleDpAudio.pdb" "$out/AppleDpAudio.inf" > "$out/SHA256SUMS.txt"
print "AppleDpAudio ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
