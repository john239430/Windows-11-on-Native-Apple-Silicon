#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build AppleSepAttest.sys (KMDF 1.33, ARM64) + AppleSepAttest.inf +
# aurora-attest.exe (zero-CRT ARM64 CLI collector) on macOS.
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
dlltool=${LLVM_DLLTOOL:-/opt/homebrew/opt/llvm/bin/llvm-dlltool}
out=${OUT_DIR:-$project_dir/build/apple-sep-attest}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" "$dlltool" \
    "$wdf_lib/wdfdriverentry.lib" "$wdk_lib/wdmsec.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

# 1. Build AppleSepAttest.sys (KMDF 1.33, ARM64)
typeset -a includes flags
includes=(
    /I "$shim" /I "$wdf_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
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
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE /DPOOL_NX_OPTIN=1
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)

"$compiler" $flags $includes "/Fo$out/AppleSepAttest.obj" -- "$driver/AppleSepAttest.c"

"$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
    /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no /integritycheck \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
    /section:.data,RWP /section:.pdata,RP /entry:FxDriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleSepAttest.unsigned.sys" \
    "/pdb:$out/AppleSepAttest.pdb" "$out/AppleSepAttest.obj" \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/wdmsec.lib" "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" \
    "$wdk_lib/libcntpr.lib" "$wdk_lib/bufferoverflowfastfailk.lib"

rm -f "$out/AppleSepAttest.sys"
if [[ -f "$certs/OEM_Test_Cert_2017.pfx" ]] && command -v osslsigncode >/dev/null 2>&1; then
    osslsigncode sign \
        -pkcs12 "$certs/OEM_Test_Cert_2017.pfx" \
        -pass "" \
        -ac "$certs/OEM_Intermediate_Cert_2017.cer" \
        -h sha256 \
        -n "Aurora AppleSepAttest Driver" \
        -in "$out/AppleSepAttest.unsigned.sys" \
        -out "$out/AppleSepAttest.sys"
    rm -f "$out/AppleSepAttest.unsigned.sys"
else
    mv "$out/AppleSepAttest.unsigned.sys" "$out/AppleSepAttest.sys"
fi

sed 's/\$ARCH\$/arm64/g' "$driver/AppleSepAttest.inx" > "$out/AppleSepAttest.inf"
cp "$driver/AppleSepAttest.cdf" "$out/AppleSepAttest.cdf"

sys_headers=$("$readobj" --file-headers --coff-imports "$out/AppleSepAttest.sys")
[[ $sys_headers == *IMAGE_FILE_MACHINE_ARM64* &&
   $sys_headers == *"Name: WDFLDR.SYS"* ]] || {
    print -u2 "AppleSepAttest.sys architecture or KMDF import is invalid"
    exit 3
}

# 2. Build aurora-attest.exe (zero-CRT ARM64 CLI collector; inbox DLLs only)
"$compiler" --target=aarch64-pc-windows-msvc /nologo /c /O2 /GS- /Zl /W4 /WX \
    /clang:-fno-builtin \
    /clang:-Wno-unknown-pragmas /clang:-Wno-ignored-attributes \
    /clang:-Wno-nonportable-include-path /clang:-Wno-pragma-pack \
    /clang:-Wno-microsoft-enum-forward-reference /clang:-Wno-unused-function \
    /D_ARM64_ /D_WIN64 /D_WIN32_WINNT=0x0A00 \
    -imsvc "$sdk_include/um" -imsvc "$sdk_include/shared" -imsvc "$wdk_include/km/crt" \
    /I "$driver" \
    "/Fo$out/aurora_attest.obj" -- "$driver/cli/aurora_attest.c"

cat > "$out/kernel32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
CloseHandle
CreateFileW
DeviceIoControl
ExitProcess
GetCommandLineW
GetCurrentProcess
GetFirmwareEnvironmentVariableW
GetLastError
GetProcessHeap
GetStdHandle
HeapAlloc
HeapFree
WriteFile
DEF

cat > "$out/advapi32.def" <<'DEF'
LIBRARY advapi32.dll
EXPORTS
AdjustTokenPrivileges
LookupPrivilegeValueW
OpenProcessToken
DEF

cat > "$out/bcrypt.def" <<'DEF'
LIBRARY bcrypt.dll
EXPORTS
BCryptGenRandom
DEF

"$dlltool" -m arm64 -d "$out/kernel32.def" -l "$out/kernel32.lib"
"$dlltool" -m arm64 -d "$out/advapi32.def" -l "$out/advapi32.lib"
"$dlltool" -m arm64 -d "$out/bcrypt.def"   -l "$out/bcrypt.lib"

"$linker" /machine:arm64 /subsystem:console /osversion:10.0 /nodefaultlib \
    /entry:mainCRTStartup /timestamp:0 /dynamicbase /nxcompat \
    "/out:$out/aurora-attest.exe" "$out/aurora_attest.obj" \
    "$out/kernel32.lib" "$out/advapi32.lib" "$out/bcrypt.lib"

exe_headers=$("$readobj" --file-headers --coff-imports "$out/aurora-attest.exe")
[[ $exe_headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 "aurora-attest.exe architecture is invalid"
    exit 4
}

# Verify aurora-attest.exe imports ONLY allowed inbox DLLs (zero CRT/forbidden imports)
python3 - "$exe_headers" <<'PY'
import re, sys
headers = sys.argv[1]
dlls = sorted({m.group(1).lower() for m in re.finditer(r"^\s*Name:\s*(\S+\.dll)\s*$", headers, re.M | re.I)})
allowed = {"kernel32.dll", "advapi32.dll", "bcrypt.dll"}
unexpected = [d for d in dlls if d not in allowed]
if not dlls or unexpected:
    sys.exit(f"aurora-attest.exe has forbidden or missing imports: dlls={dlls} unexpected={unexpected}")
print(f"aurora-attest.exe imports verified clean: {', '.join(dlls)}")
PY

shasum -a 256 "$out/AppleSepAttest.sys" "$out/AppleSepAttest.pdb" \
    "$out/AppleSepAttest.inf" "$out/aurora-attest.exe" > "$out/SHA256SUMS.txt"
print "AppleSepAttest ARM64 package + aurora-attest.exe built at $out"
cat "$out/SHA256SUMS.txt"
