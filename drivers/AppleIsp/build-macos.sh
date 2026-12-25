#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Cross-build the J414s ISP (FaceTime camera) AVStream minidriver for Windows
# ARM64 from macOS, using clang-cl + lld-link against the pinned WDK/SDK.
# Structure follows drivers/AppleMcaAudio/build-macos.sh; the differences are
# all consequences of this being an AVStream driver rather than a KMDF one:
#
#   * entry point is DriverEntry, not FxDriverEntry -- KsInitializeDriver owns
#     the dispatch table, so there is no wdfdriverentry.lib and no KmdfService
#     stanza in the INF;
#   * ks.lib and ksguid.lib are linked from the WDK's km/ARM64 directory;
#   * ks.h and ksmedia.h come from the *SDK's* shared directory (they are not
#     in the WDK at all), which the include list below already covers.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
dlltool=${LLVM_DLLTOOL:-/opt/homebrew/opt/llvm/bin/llvm-dlltool}
out=${OUT_DIR:-$project_dir/build/apple-isp}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" \
    "$wdk_lib/ks.lib" "$wdk_lib/ksguid.lib" \
    "$sdk_include/shared/ks.h" "$sdk_include/shared/ksmedia.h"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
# The same wdm.h token-pasting patch AppleMcaAudio needs: `&##_variable` is not
# a valid paste and clang rejects it where MSVC quietly accepts it.
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
    /I "$project_dir/common/adt"
    /I "$project_dir/common/ane"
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
    # KS descriptor tables are deeply nested aggregate literals with large
    # trailing reserved regions; the WDK's own AVStream samples do not build
    # with these two enabled either.  Everything they would catch in this
    # driver is caught instead by AppleIspValidatePublishedFormats(), which
    # compares the descriptors against the host-tested mode table at run time.
    /clang:-Wno-missing-braces /clang:-Wno-missing-field-initializers
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
# The five *Core.c units are the host-tested seams and carry every hardware
# fact.  AppleDartCore.c is reused from ../AppleDart for the leaf-PTE codec
# rather than duplicated -- the AppleMcaAudio/AppleI2cCore precedent.
sources=(
    "$driver/AppleIspCore.c"
    "$driver/AppleIspIpcCore.c"
    "$driver/AppleIspCmdCore.c"
    "$driver/AppleIspBootCore.c"
    "$driver/AppleIspIovaCore.c"
    "$driver/../AppleDart/AppleDartCore.c"
    "$driver/AppleIspDart.c"
    "$driver/AppleIspStreamCore.c"
    "$driver/AppleIspHw.c"
    "$driver/AppleIspStream.c"
    "$driver/AppleIspDirect.c"
    "$driver/AppleIspAne.c"
    "$driver/AppleIspT6031.c"
    "$driver/AppleIspT8142.c"
    "$driver/AppleIspT8152.c"
    "$driver/AppleIsp.c"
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
    /debug:full /timestamp:0 "/out:$out/AppleIsp.unsigned.sys" \
    "/pdb:$out/AppleIsp.pdb" $objects \
    "$wdk_lib/ks.lib" "$wdk_lib/ksguid.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

certs=${CERTS_ROOT:-$wdk/tools/certificates}
if [[ -f "$certs/OEM_Test_Cert_2017.pfx" ]]; then
    rm -f "$out/AppleIsp.sys"
    osslsigncode sign \
        -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" \
        -pass "" \
        -ac "$certs/OEM_Intermediate_Cert_2017.cer" \
        -h sha256 \
        -n "Aurora AppleIsp Driver" \
        -in "$out/AppleIsp.unsigned.sys" \
        -out "$out/AppleIsp.sys"
else
    cp "$out/AppleIsp.unsigned.sys" "$out/AppleIsp.sys"
fi

# Build user-mode E2E capture + root PDO installer CLI (isp-capture.exe)
if [[ -f "$driver/tools/isp-capture.c" ]]; then
    "$compiler" --target=aarch64-pc-windows-msvc /nologo /c /O2 /GS- /Zl /W4 /WX \
        /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes \
        /clang:-Wno-nonportable-include-path /clang:-Wno-pragma-pack \
        /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-unused-function \
        /clang:-Wno-ignored-pragma-intrinsic /clang:-Wno-microsoft-anon-tag \
        /clang:-Wno-visibility /clang:-Wno-deprecated-declarations \
        /D_ARM64_ /D_WIN64 /D_WIN32_WINNT=0x0A00 \
        -imsvc "$sdk_include/um" -imsvc "$sdk_include/shared" -imsvc "$wdk_include/km/crt" \
        "/Fo$out/isp-capture.obj" -- "$driver/tools/isp-capture.c"

    cat > "$out/kernel32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
CreateFileA
CreateFileW
DeviceIoControl
CloseHandle
GetLastError
GetStdHandle
WriteFile
GetProcessHeap
HeapAlloc
HeapFree
GetCommandLineA
LoadLibraryA
GetProcAddress
QueryPerformanceFrequency
QueryPerformanceCounter
ExitProcess
DEF
    "$dlltool" -m arm64 -d "$out/kernel32.def" -l "$out/kernel32.lib"
    "$linker" /machine:arm64 /subsystem:console /osversion:10.0 /nodefaultlib \
        /entry:mainCRTStartup /timestamp:0 /dynamicbase /nxcompat \
        "/out:$out/isp-capture.exe" "$out/isp-capture.obj" "$out/kernel32.lib"
fi

sed 's/\$ARCH\$/arm64/g' "$driver/AppleIsp.inx" > "$out/AppleIsp.inf"
headers=$("$readobj" --file-headers --coff-imports "$out/AppleIsp.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* && $headers == *"Name: ks.sys"* ]] || {
    print -u2 "AppleIsp architecture or AVStream import is invalid"
    exit 3
}
shasum -a 256 "$out/AppleIsp.sys" "$out/AppleIsp.pdb" "$out/AppleIsp.inf" \
    > "$out/SHA256SUMS.txt"
print "AppleIsp ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
