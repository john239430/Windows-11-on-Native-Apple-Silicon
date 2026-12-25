#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleAne.sys (WDDM 2.6 MCDM NPU driver) +
# AppleAne.inf + ane-test.exe (ARM64 Windows for M5 / T8142 H17 ANE).
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
certs=${CERTS_ROOT:-$wdk/tools/certificates}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-$(command -v lld-link || echo /opt/homebrew/opt/lld/bin/lld-link)}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-ane}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" "$wdk_lib/ntoskrnl.lib" "$wdk_lib/displib.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim"
    /I "$wdk_include/km/crt"
    /I "$wdk_include/km"
    /I "$wdk_include/shared"
    /I "$sdk_include/shared"
    /I "$sdk_include/ucrt"
    /I "$driver"
    /I "$project_dir/common/adt"
    /I "$project_dir/common/ane"
    /I "$driver/../AppleDart"
)
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /O2 /Z7 /W4 /WX /kernel /GS-
    /guard:cf /Zl /clang:-mgeneral-regs-only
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
    /clang:-Wno-microsoft-include
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE /DPOOL_NX_OPTIN=1
    /DAPPLE_ANE_MCDM=1
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)

sources=(
    "$driver/../AppleDart/AppleDartCore.c"
    "$driver/AppleAne.c"
    "$driver/AppleAneMcdm.c"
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
    /section:.data,RWP /section:.pdata,RP /entry:DriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleAne.unsigned.sys" \
    "/pdb:$out/AppleAne.pdb" $objects \
    "$wdk_lib/displib.lib" "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" \
    "$wdk_lib/libcntpr.lib" "$wdk_lib/bufferoverflowfastfailk.lib"

# Verify displib.lib linked cleanly (runtime DxgKrnl binding)
python3 - "$out/AppleAne.unsigned.sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
for needle in ("\\Device\\DxgKrnl", "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\DXGKrnl"):
    if data.find(needle.encode("utf-16-le")) < 0:
        sys.exit(f"error: displib.lib did not link (missing {needle})")
PY

rm -f "$out/AppleAne.sys"
osslsigncode sign \
    -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" \
    -pass "" \
    -ac "$certs/OEM_Intermediate_Cert_2017.cer" \
    -h sha256 \
    -n "Aurora AppleAne MCDM NPU Driver" \
    -in "$out/AppleAne.unsigned.sys" \
    -out "$out/AppleAne.sys"

sed 's/\$ARCH\$/arm64/g' "$driver/AppleAne.inx" > "$out/AppleAne.inf"

# Build user-mode E2E test ane-test.exe (zero CRT deps, kernel32.dll only)
"$compiler" --target=aarch64-pc-windows-msvc /nologo /c /O2 /GS- /Zl /W4 /WX \
    /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes \
    /clang:-Wno-nonportable-include-path /clang:-Wno-pragma-pack \
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-unused-function \
    /D_ARM64_ /D_WIN64 /D_WIN32_WINNT=0x0A00 \
    -imsvc "$sdk_include/um" -imsvc "$sdk_include/shared" -imsvc "$wdk_include/km/crt" \
    /I "$driver" /I "$driver/tools" \
    "/Fo$out/ane-test.obj" -- "$driver/tools/ane-test.c"

cat > "$out/kernel32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
CreateFileA
DeviceIoControl
CloseHandle
GetFileSizeEx
GetLastError
GetStdHandle
ReadFile
WriteFile
GetProcessHeap
HeapAlloc
HeapFree
GetCommandLineA
LoadLibraryA
GetProcAddress
QueryPerformanceFrequency
QueryPerformanceCounter
Sleep
ExitProcess
DEF
/opt/homebrew/opt/llvm/bin/llvm-dlltool -m arm64 -d "$out/kernel32.def" -l "$out/kernel32.lib"

"$linker" /machine:arm64 /subsystem:console /osversion:10.0 /nodefaultlib \
    /entry:mainCRTStartup /timestamp:0 /dynamicbase /nxcompat \
    "/out:$out/ane-test.exe" "$out/ane-test.obj" "$out/kernel32.lib"

shasum -a 256 "$out/AppleAne.sys" "$out/AppleAne.inf" "$out/ane-test.exe" > "$out/SHA256SUMS.txt"
print "AppleAne MCDM NPU ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
