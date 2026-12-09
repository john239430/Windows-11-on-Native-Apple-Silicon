#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleUsb4.sys (KMDF) + usb4-status.exe for ARM64 Windows on macOS.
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
dlltool=${LLVM_DLLTOOL:-/opt/homebrew/opt/llvm/bin/llvm-dlltool}
out=${OUT_DIR:-$project_dir/build/apple-usb4}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" "$dlltool" "$wdf_lib/wdfdriverentry.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim" /I "$wdf_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver" /I "$driver/.."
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
    "$driver/AppleUsb4.c"
    "$driver/AppleUsb4RouterCore.c"
    "$driver/AppleUsb4TunnelCore.c"
    "$driver/AppleUsb4PcieCore.c"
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
    /debug:full /timestamp:0 "/out:$out/AppleUsb4.unsigned.sys" \
    "/pdb:$out/AppleUsb4.pdb" $objects \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

rm -f "$out/AppleUsb4.sys"
if [[ -f "$certs/OEM_Test_Cert_2017.pfx" ]] && command -v osslsigncode >/dev/null 2>&1; then
    osslsigncode sign \
        -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" \
        -pass "" \
        -ac "$certs/OEM_Intermediate_Cert_2017.cer" \
        -h sha256 \
        -n "Aurora AppleUsb4 Driver" \
        -in "$out/AppleUsb4.unsigned.sys" \
        -out "$out/AppleUsb4.sys"
    rm -f "$out/AppleUsb4.unsigned.sys"
else
    mv "$out/AppleUsb4.unsigned.sys" "$out/AppleUsb4.sys"
fi

sed 's/\$ARCH\$/arm64/g' "$driver/AppleUsb4.inx" > "$out/AppleUsb4.inf"
headers=$("$readobj" --file-headers --coff-imports "$out/AppleUsb4.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* &&
   $headers == *"Name: WDFLDR.SYS"* ]] || {
    print -u2 "AppleUsb4 architecture or KMDF import is invalid"
    exit 3
}

# Build usb4-status.exe (ARM64 Windows user-mode diagnostic CLI, zero CRT deps)
"$compiler" --target=aarch64-pc-windows-msvc /nologo /c /O2 /GS- /Zl /W4 /WX \
    /clang:-fno-builtin \
    /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes \
    /clang:-Wno-nonportable-include-path /clang:-Wno-pragma-pack \
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-unused-function \
    /D_ARM64_ /D_WIN64 /D_WIN32_WINNT=0x0A00 \
    -imsvc "$sdk_include/um" -imsvc "$sdk_include/shared" -imsvc "$wdk_include/km/crt" \
    /I "$driver" \
    "/Fo$out/usb4-status.obj" -- "$driver/usb4-status.c"

cat > "$out/kernel32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
CreateFileA
DeviceIoControl
CloseHandle
GetLastError
GetStdHandle
WriteFile
GetCommandLineA
ExitProcess
DEF

cat > "$out/ntdll.def" <<'DEF'
LIBRARY ntdll.dll
EXPORTS
_vsnprintf
DEF

"$dlltool" -m arm64 -d "$out/kernel32.def" -l "$out/kernel32.lib"
"$dlltool" -m arm64 -d "$out/ntdll.def" -l "$out/ntdll.lib"

"$linker" /machine:arm64 /subsystem:console /osversion:10.0 /nodefaultlib \
    /entry:mainCRTStartup /timestamp:0 /dynamicbase /nxcompat \
    "/out:$out/usb4-status.exe" "$out/usb4-status.obj" \
    "$out/kernel32.lib" "$out/ntdll.lib"

shasum -a 256 "$out/AppleUsb4.sys" "$out/AppleUsb4.pdb" \
    "$out/AppleUsb4.inf" "$out/usb4-status.exe" > "$out/SHA256SUMS.txt"
print "AppleUsb4 ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
