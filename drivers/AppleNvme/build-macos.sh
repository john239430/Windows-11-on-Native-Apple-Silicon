#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-nvme}
readonly_validation=${NTASI_APPLE_NVME_READONLY_VALIDATION:-0}
internal_boot=${NTASI_APPLE_NVME_INTERNAL_BOOT:-0}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" \
    "$wdk_include/km/storport.h" \
    "$wdk_lib/storport.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

[[ $readonly_validation == [01] && $internal_boot == [01] ]] || {
    print -u2 'NTASI_APPLE_NVME_READONLY_VALIDATION and NTASI_APPLE_NVME_INTERNAL_BOOT must be 0 or 1'
    exit 2
}
if (( readonly_validation && internal_boot )); then
    print -u2 'read-only validation and internal-boot are mutually exclusive'
    exit 2
fi
# The same three packages tools/internal/driver/build-apple-nvme-macos.sh
# stamps: only internal-boot makes AppleNvmeSart3 boot-start.
readonly_parameter=''
sart3_start_type=3
build_mode=standard
if (( readonly_validation )); then
    readonly_parameter=';readonly=1'
    build_mode=readonly-validation
elif (( internal_boot )); then
    sart3_start_type=0
    build_mode=internal-boot
fi

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
)
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /O2 /W4 /WX /kernel /GS-
    /guard:cf /Zl /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable /clang:-Wno-switch
    /clang:-Wno-extra-tokens /clang:-Wno-static-in-inline
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DNTASI_APPLE_NVME_REQUIRE_READ_ONLY=$readonly_validation
    /DAPPLE_NVME_ENABLE_DIAGNOSTICS=0
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$driver/AppleNvmeCore.c"
    "$driver/AppleNvmePrpCore.c"
    "$driver/AppleNvmeScsiPolicyCore.c"
    "$driver/AppleNvmeHibernateCore.c"
    "$driver/AppleNvmeControllerCore.c"
    "$driver/AppleNvmeBlockCore.c"
    "$driver/../AppleDart/AppleSartCore.c"
    "$driver/../AppleDart/AppleSartRuntimeCore.c"
    "$driver/../AppleRtkit/AppleAscCore.c"
    "$driver/../AppleRtkit/AppleRtkitCore.c"
    "$driver/../AppleRtkit/AppleRtkitRuntimeCore.c"
    "$driver/AppleNvme.c"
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
    /section:.data,RWP /section:.pdata,RP /entry:GsDriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleNvme.sys" \
    "/pdb:$out/AppleNvme.pdb" $objects \
    "$wdk_lib/storport.lib" "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" \
    "$wdk_lib/libcntpr.lib" "$wdk_lib/bufferoverflowfastfailk.lib"

sed -e 's/\$ARCH\$/arm64/g' \
    -e "s/\\\$READONLY_PARAMETER\\\$/$readonly_parameter/g" \
    -e "s/\\\$SART3_START_TYPE\\\$/$sart3_start_type/g" \
    "$driver/AppleNvme.inx" > "$out/AppleNvme.inf"
if grep -qE '\$[A-Za-z][A-Za-z0-9_]*\$' "$out/AppleNvme.inf"; then
    print -u2 "AppleNvme.inf contains unresolved stamp variables"
    exit 3
fi
{
    print 'schema=1'
    print "mode=$build_mode"
    print "require_read_only=$readonly_validation"
    print "binary_marker=NTASI_APPLE_NVME_READONLY_REQUIRED=$readonly_validation"
    if (( internal_boot )); then
        print 'internal_boot=1'
        print 'sart3_start_type=0'
    fi
} > "$out/BUILD-MODE.txt"
headers=$("$readobj" --file-headers --coff-imports "$out/AppleNvme.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* &&
   $headers == *"Name: storport.sys"* ]] || {
    print -u2 "AppleNvme architecture or storport import is invalid"
    exit 3
}
shasum -a 256 "$out/AppleNvme.sys" "$out/AppleNvme.pdb" \
    "$out/AppleNvme.inf" "$out/BUILD-MODE.txt" > "$out/SHA256SUMS.txt"
print "AppleNvme ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
