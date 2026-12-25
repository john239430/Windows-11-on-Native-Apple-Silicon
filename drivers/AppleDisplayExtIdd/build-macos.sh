#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and stage AppleDisplayExtIdd.dll (UMDF 2.33 / IddCx 1.8) for ARM64 Windows.
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-$(command -v lld-link || echo /opt/homebrew/opt/lld/bin/lld-link)}
out=${OUT_DIR:-$project_dir/build/apple-display-ext-idd}
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
umdf_include=$wdk/Include/wdf/umdf/2.33
iddcx_include=$wdk_include/um/iddcx/1.8
umdf_lib=$wdk/Lib/wdf/umdf/ARM64/2.33
iddcx_lib=$wdk/Lib/10.0.26100.0/um/ARM64/iddcx/1.8
if [[ -n "${SDK_UM_LIB:-}" ]]; then
    sdk_lib=$SDK_UM_LIB
elif [[ -d "$sdk/Lib/10.0.26100.0/um/arm64" ]]; then
    sdk_lib=$sdk/Lib/10.0.26100.0/um/arm64
else
    sdk_lib=$sdk/um/arm64
fi

mkdir -p "$out" "$out/wdk-clang-include"
shim=$out/wdk-clang-include
cp "$umdf_include/wdf.h" "$shim/wdf.h"
sed 's/\&##/\&/g' "$umdf_include/WudfWdm.h" > "$shim/WudfWdm.h"
python3 - "$iddcx_include/IddCx.h" "$shim/IddCx.h" <<'PY'
import re, sys
src = open(sys.argv[1], "r", errors="replace").read()
defs_struct = set(re.findall(r'(?m)^\s*struct\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:;|\r?\n\s*\{|\{)', src))
src = re.sub(r'(?m)^(\s*enum\s+[A-Za-z_][A-Za-z0-9_]*)\s*:\s*[A-Za-z0-9_]+', r'\1', src)
defs_enum = set(re.findall(r'(?m)^\s*enum\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:;|\r?\n\s*\{|\{)', src))
fwd = [f"typedef struct {t} {t};" for t in sorted(defs_struct)] + \
      [f"typedef enum {t} {t};" for t in sorted(defs_enum)]
m = re.search(r'(?m)^WDF_EXTERN_C_START\s*$', src)
if m:
    ins = m.end()
    src = src[:ins] + "\n#ifndef __cplusplus\n" + "\n".join(fwd) + "\n#endif\n" + src[ins:]
open(sys.argv[2], "w").write(src)
PY

"$compiler" --target=aarch64-pc-windows-msvc /nologo /c /O2 /Z7 /W3 /GS- /Zl \
    /D_ARM64_ /DARM64 /D_WIN64 /DUMDF_VERSION_MAJOR=2 /DUMDF_VERSION_MINOR=33 \
    /DIDDCX_VERSION_MAJOR=1 /DIDDCX_VERSION_MINOR=8 \
    /I "$shim" /I "$umdf_include" /I "$iddcx_include" /I "$wdk_include/um" /I "$wdk_include/shared" \
    /I "$sdk_include/um" /I "$sdk_include/shared" /I "$wdk_include/km/crt" \
    /I "$driver" /I "$project_dir/drivers/AppleDisplayExt" \
    "/Fo$out/AppleDisplayExtIdd.obj" -- "$driver/AppleDisplayExtIdd.c"

dlltool=${LLVM_DLLTOOL:-/opt/homebrew/opt/llvm/bin/llvm-dlltool}
cat > "$out/idd_kernel32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
CancelSynchronousIo
CloseHandle
CreateEventW
CreateFileA
CreateThread
DeviceIoControl
FreeLibrary
GetCurrentThread
GetLastError
GetProcAddress
GetProcessHeap
HeapAlloc
HeapFree
LoadLibraryA
ResetEvent
SetEvent
SetThreadPriority
WaitForMultipleObjects
WaitForSingleObject
DEF
cat > "$out/idd_d3d11.def" <<'DEF'
LIBRARY d3d11.dll
EXPORTS
D3D11CreateDevice
DEF
cat > "$out/idd_dxgi.def" <<'DEF'
LIBRARY dxgi.dll
EXPORTS
CreateDXGIFactory1
DEF
cat > "$out/idd_ntdll.def" <<'DEF'
LIBRARY ntdll.dll
EXPORTS
DbgPrintEx
DEF
for mod in kernel32 d3d11 dxgi ntdll; do
    "$dlltool" -m arm64 -d "$out/idd_${mod}.def" -l "$out/idd_${mod}.lib"
done

"$linker" /nologo /machine:ARM64 /dll /subsystem:windows,6.0 /entry:DllMain /nodefaultlib /debug \
    /merge:_guard_check_icall_=.rdata /merge:_guard_dispatch_icall_=.rdata \
    /section:.data,RW \
    /libpath:"$sdk_lib" /libpath:"$wdk/Lib/10.0.26100.0/um/ARM64" \
    "/out:$out/AppleDisplayExtIdd.dll" "$out/AppleDisplayExtIdd.obj" \
    "$umdf_lib/WdfDriverStubUm.lib" "$iddcx_lib/iddcxstub.lib" "$sdk_lib/Uuid.Lib" \
    "$out/idd_kernel32.lib" "$out/idd_ntdll.lib" "$out/idd_d3d11.lib" "$out/idd_dxgi.lib"
cp "$driver/AppleDisplayExtIdd.inx" "$out/AppleDisplayExtIdd.inf"
