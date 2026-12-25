#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-bcm-bluetooth}
driver=$project_dir/drivers/AppleBcmBluetooth
shim=$out/wdk-clang-include

wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
acx_include=$wdk_include/km/acx/km/1.1
acx_lib=$wdk_lib/acx/km/1.1

for required in \
    "$compiler" "$linker" "$readobj" \
    "$wdk_include/km/bthxddi.h" "$wdk_include/km/bthhfpddi.h" \
    "$wdf_include/wdf.h" "$acx_include/acx.h" \
    "$sdk_include/shared/ntdef.h" \
    "$wdf_lib/wdfdriverentry.lib" "$acx_lib/acxstub.lib" \
    "$wdk_lib/ntoskrnl.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim"
    /I "$wdf_include"
    /I "$acx_include"
    /I "$wdk_include/km/crt"
    /I "$wdk_include/km"
    /I "$wdk_include/shared"
    /I "$sdk_include/shared"
    /I "$sdk_include/ucrt"
    /I "$driver"
)
flags=(
    --target=aarch64-pc-windows-msvc
    /nologo /c /W4 /WX /kernel /GS- /guard:cf /Zl
    /clang:-Wno-unknown-pragmas
    /clang:-Wno-ignored-attributes
    /clang:-Wno-nonportable-include-path
    /clang:-Wno-ignored-pragma-intrinsic
    /clang:-Wno-pragma-pack
    /clang:-Wno-microsoft-enum-forward-reference
    /clang:-Wno-visibility
    /clang:-Wno-deprecated-declarations
    /clang:-Wno-microsoft-anon-tag
    /clang:-Wno-unused-but-set-variable
    /clang:-Wno-switch
    /clang:-Wno-extra-tokens
    /clang:-Wno-static-in-inline
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DACX_VERSION_MAJOR=1 /DACX_VERSION_MINOR=1
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
    /DDBG=1
)
sources=(
    "$driver/AppleBcmBluetooth.c"
    "$driver/AppleBcmBluetoothCore.c"
    "$driver/AppleBcmBtHfpCore.c"
    "$driver/AppleBcmBtHfpAcx.c"
    "$driver/AppleBcmBluetoothOtp.c"
    "$driver/AppleBcmBluetoothManifest.c"
    "$driver/AppleBcmBluetoothTelemetry.c"
    "$driver/../AppleBcmCommon/AppleBcmRing.c"
    # The ONE reconciled DART client contract + its shared Windows transport.
    # AppleBcmBluetoothDart{,Core}.c are gone: they implemented a superseded
    # Bluetooth-only proposal (invented GUID, public IOCTLs, four-phase
    # protocol) that AppleDart.sys never published.
    "$driver/../AppleBcmCommon/AppleDartClientAbi.c"
    "$driver/../AppleBcmCommon/AppleBcmMsiDiag.c"
    "$driver/../AppleBcmCommon/AppleBcmInterruptDiag.c"
    "$driver/../AppleBcmCommon/AppleBcmDartClient.c"
)
objects=()

for source in $sources; do
    object=$out/${source:t:r}.obj
    typeset -a extra
    # The shared DART client now includes <wdmguid.h> itself (with INITGUID)
    # for GUID_DEVICE_INTERFACE_ARRIVAL, so the per-TU force-include shim this
    # build used to need is gone. wdmguid.h has no include guard, so a /FI
    # shim on top of that self-contained include would double-define every
    # GUID in it.
    "$compiler" $flags $includes "/Fo$object" -- "$source"
    objects+=("$object")
done

"$linker" \
    /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
    /merge:memcmp_=.text /merge:memcpy_=.text \
    /merge:memmove_=.text /merge:memset_=.text \
    /section:.text,ERP /section:.rdata,RP /section:.data,RWP \
    /section:.pdata,RP \
    /entry:FxDriverEntry /debug:full /timestamp:0 \
    "/out:$out/AppleBcmBluetooth.sys" "/pdb:$out/AppleBcmBluetooth.pdb" \
    $objects \
    "$acx_lib/acxstub.lib" \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" \
    "$wdk_lib/libcntpr.lib" "$wdk_lib/ksguid.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

sed 's/\$ARCH\$/arm64/g' "$driver/AppleBcmBluetooth.inx" > \
    "$out/AppleBcmBluetooth.inf"
if rg -q '\$[A-Za-z][A-Za-z0-9_]*\$' "$out/AppleBcmBluetooth.inf"; then
    print -u2 "AppleBcmBluetooth.inf contains unresolved stamp variables"
    exit 3
fi
sed 's/\$ARCH\$/arm64/g' "$driver/AppleBcmBtHfpAudio.inx" > \
    "$out/AppleBcmBtHfpAudio.inf"
if rg -q '\$[A-Za-z][A-Za-z0-9_]*\$' "$out/AppleBcmBtHfpAudio.inf"; then
    print -u2 "AppleBcmBtHfpAudio.inf contains unresolved stamp variables"
    exit 3
fi
headers=$("$readobj" --file-headers --coff-imports \
    "$out/AppleBcmBluetooth.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 "AppleBcmBluetooth.sys is not ARM64"
    exit 3
}
[[ $headers == *"Name: WDFLDR.SYS"* ]] || {
    print -u2 "AppleBcmBluetooth.sys is not linked to KMDF"
    exit 3
}
[[ $headers != *IMAGE_DLL_CHARACTERISTICS_TERMINAL_SERVER_AWARE* ]] || {
    print -u2 "AppleBcmBluetooth.sys has the invalid terminal-server-aware flag"
    exit 3
}

shasum -a 256 "$out/AppleBcmBluetooth.sys" \
    "$out/AppleBcmBluetooth.pdb" "$out/AppleBcmBluetooth.inf" \
    "$out/AppleBcmBtHfpAudio.inf" > \
    "$out/SHA256SUMS.txt"
print "AppleBcmBluetooth ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
