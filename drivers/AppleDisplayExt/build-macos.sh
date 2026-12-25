#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and stage AppleDisplayExt.sys (KMDF) + dispext_ctl.exe for ARM64 Windows.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-$(command -v lld-link || echo /opt/homebrew/opt/lld/bin/lld-link)}
out=${OUT_DIR:-$project_dir/build/apple-display-ext}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i.bak 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim" /I "$wdf_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt"
    /I "$driver" /I "$project_dir/common/adt" /I "$project_dir/common/dcp" /I "$project_dir/drivers/AppleDisplay" /I "$project_dir/drivers/AppleDart"
    /I "$project_dir/drivers/AppleRtkit" /I "$project_dir/drivers/AppleDcp" /I "$project_dir/drivers/AppleTypeC"
)
flags=(
    --target=aarch64-pc-windows-msvc /nologo /c /O2 /Z7 /W3 /kernel /GS-
    /Zl /clang:-mgeneral-regs-only
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE /DPOOL_NX_OPTIN=1
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$driver/AppleDisplayExt.c"
    "$project_dir/drivers/AppleDisplay/AppleDisplayDartPlatform.c"
    "$project_dir/drivers/AppleDart/AppleDartCore.c"
    "$project_dir/drivers/AppleDart/AppleDartHandoffCore.c"
    "$project_dir/drivers/AppleDart/AppleDartInheritedLookupCore.c"
    "$project_dir/drivers/AppleDart/AppleDartT8110DomainCore.c"
    "$project_dir/drivers/AppleDart/AppleDartT8110HandoffMmioCore.c"
    "$project_dir/drivers/AppleRtkit/AppleAscCore.c"
    "$project_dir/drivers/AppleRtkit/AppleRtkitCore.c"
    "$project_dir/drivers/AppleRtkit/AppleRtkitRuntimeCore.c"
    "$project_dir/drivers/AppleRtkit/AppleAfkCore.c"
    "$project_dir/drivers/AppleRtkit/AppleAfkRuntimeCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpRtkitTransportCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpAfkTransportCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpServiceCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpIbootCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpIbootRuntimeCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpDptxCore.c"
    "$project_dir/drivers/AppleDcp/AppleDcpAvAudioCore.c"
)
objects=()
for source in $sources; do
    object=$out/${source:t:r}.obj
    "$compiler" $flags $includes "/Fo$object" -- "$source"
    objects+=("$object")
done

"$linker" /nologo /machine:ARM64 /driver /subsystem:native,10.00 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no /integritycheck \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /merge:strlen_=.text \
    /merge:_guard_check_icall_=.rdata /merge:_guard_dispatch_icall_=.rdata \
    /section:.text,ERP /section:.rdata,RP /section:.data,RWP /section:.pdata,RP \
    /entry:FxDriverEntry /debug \
    "/out:$out/AppleDisplayExt.sys" $objects \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" \
    "$wdk_lib/libcntpr.lib" "$wdk_lib/bufferoverflowfastfailk.lib"
cp "$driver/AppleDisplayExt.inx" "$out/AppleDisplayExt.inf"

# Build dispext_ctl.exe (ARM64 Windows user-mode diagnostic & root-device CLI, zero CRT deps)
"$compiler" --target=aarch64-pc-windows-msvc /nologo /c /O2 /GS- /Zl /W3 \
    /clang:-fno-builtin \
    /D_ARM64_ /DARM64 /D_WIN64 /D_WIN32_WINNT=0x0A00 \
    -imsvc "$sdk_include/um" -imsvc "$sdk_include/shared" -imsvc "$wdk_include/km/crt" \
    /I "$driver" /I "$project_dir/drivers/AppleTypeC" \
    "/Fo$out/dispext_ctl.obj" -- "$driver/dispext_ctl.c"

dlltool=${LLVM_DLLTOOL:-/opt/homebrew/opt/llvm/bin/llvm-dlltool}
cat > "$out/ctl_kernel32.def" <<'DEF'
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
MultiByteToWideChar
DEF
cat > "$out/ctl_user32.def" <<'DEF'
LIBRARY user32.dll
EXPORTS
wvsprintfA
DEF
cat > "$out/ctl_setupapi.def" <<'DEF'
LIBRARY setupapi.dll
EXPORTS
SetupDiGetINFClassW
SetupDiCreateDeviceInfoList
SetupDiCreateDeviceInfoW
SetupDiSetDeviceRegistryPropertyW
SetupDiCallClassInstaller
SetupDiDestroyDeviceInfoList
DEF
cat > "$out/ctl_newdev.def" <<'DEF'
LIBRARY newdev.dll
EXPORTS
UpdateDriverForPlugAndPlayDevicesW
DEF
cat > "$out/ctl_ntdll.def" <<'DEF'
LIBRARY ntdll.dll
EXPORTS
strcmp
atoi
wcslen
DEF
for mod in kernel32 user32 setupapi newdev ntdll; do
    "$dlltool" -m arm64 -d "$out/ctl_${mod}.def" -l "$out/ctl_${mod}.lib"
done

"$linker" /nologo /machine:ARM64 /subsystem:console /osversion:10.0 /nodefaultlib \
    /entry:mainCRTStartup /timestamp:0 /dynamicbase /nxcompat \
    "/out:$out/dispext_ctl.exe" "$out/dispext_ctl.obj" \
    "$out/ctl_kernel32.lib" "$out/ctl_user32.lib" "$out/ctl_setupapi.lib" \
    "$out/ctl_newdev.lib" "$out/ctl_ntdll.lib"
