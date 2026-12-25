#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleUsb4Net.sys (NDIS 6.30) + install-usb4net.exe on macOS.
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
out=${OUT_DIR:-$project_dir/build/apple-usb4-net}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" "$dlltool" "$wdk_lib/ndis.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags
includes=(
    /I "$shim"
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
    /DNDIS_MINIPORT_DRIVER=1 /DNDIS630_MINIPORT=1
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)

"$compiler" $flags $includes "/Fo$out/AppleUsb4Net.obj" -- "$driver/AppleUsb4Net.c"

"$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no /integritycheck \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
    /section:.data,RWP /section:.pdata,RP /entry:DriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleUsb4Net.unsigned.sys" \
    "/pdb:$out/AppleUsb4Net.pdb" "$out/AppleUsb4Net.obj" \
    "$wdk_lib/ndis.lib" "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" \
    "$wdk_lib/libcntpr.lib" "$wdk_lib/bufferoverflowfastfailk.lib"

rm -f "$out/AppleUsb4Net.sys"
if [[ -f "$certs/OEM_Test_Cert_2017.pfx" ]] && command -v osslsigncode >/dev/null 2>&1; then
    osslsigncode sign \
        -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" \
        -pass "" \
        -ac "$certs/OEM_Intermediate_Cert_2017.cer" \
        -h sha256 \
        -n "Aurora AppleUsb4Net Driver" \
        -in "$out/AppleUsb4Net.unsigned.sys" \
        -out "$out/AppleUsb4Net.sys"
    rm -f "$out/AppleUsb4Net.unsigned.sys"
else
    mv "$out/AppleUsb4Net.unsigned.sys" "$out/AppleUsb4Net.sys"
fi

sed 's/\$ARCH\$/arm64/g' "$driver/AppleUsb4Net.inx" > "$out/AppleUsb4Net.inf"

headers=$("$readobj" --file-headers --coff-imports "$out/AppleUsb4Net.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* &&
   $headers == *"Name: NDIS.SYS"* ]] || {
    print -u2 "AppleUsb4Net architecture or NDIS import is invalid"
    exit 3
}

# Build install-usb4net.exe (ARM64 zero-CRT SetupAPI root-device installer)
"$compiler" --target=aarch64-pc-windows-msvc /nologo /c /O2 /GS- /Zl /W4 /WX \
    /clang:-fno-builtin \
    /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes \
    /clang:-Wno-nonportable-include-path /clang:-Wno-pragma-pack \
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-unused-function \
    /D_ARM64_ /D_WIN64 /D_WIN32_WINNT=0x0A00 \
    -imsvc "$sdk_include/um" -imsvc "$sdk_include/shared" -imsvc "$wdk_include/km/crt" \
    /I "$driver" \
    "/Fo$out/install-usb4net.obj" -- "$driver/install-usb4net.c"

cat > "$out/kernel32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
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

cat > "$out/setupapi.def" <<'DEF'
LIBRARY setupapi.dll
EXPORTS
SetupDiCreateDeviceInfoList
SetupDiCreateDeviceInfoA
SetupDiSetDeviceRegistryPropertyA
SetupDiCallClassInstaller
SetupDiDestroyDeviceInfoList
DEF

cat > "$out/newdev.def" <<'DEF'
LIBRARY newdev.dll
EXPORTS
UpdateDriverForPlugAndPlayDevicesA
DEF

"$dlltool" -m arm64 -d "$out/kernel32.def" -l "$out/kernel32.lib"
"$dlltool" -m arm64 -d "$out/ntdll.def" -l "$out/ntdll.lib"
"$dlltool" -m arm64 -d "$out/setupapi.def" -l "$out/setupapi.lib"
"$dlltool" -m arm64 -d "$out/newdev.def" -l "$out/newdev.lib"

"$linker" /machine:arm64 /subsystem:console /osversion:10.0 /nodefaultlib \
    /entry:mainCRTStartup /timestamp:0 /dynamicbase /nxcompat \
    "/out:$out/install-usb4net.exe" "$out/install-usb4net.obj" \
    "$out/kernel32.lib" "$out/ntdll.lib" "$out/setupapi.lib" "$out/newdev.lib"

shasum -a 256 "$out/AppleUsb4Net.sys" "$out/AppleUsb4Net.pdb" \
    "$out/AppleUsb4Net.inf" "$out/install-usb4net.exe" > "$out/SHA256SUMS.txt"
print "AppleUsb4Net ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
