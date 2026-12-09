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
out=${OUT_DIR:-$project_dir/build/apple-smc-gpio}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" \
    "$wdk_include/km/gpioclx.h" "$wdk_lib/msgpioclxstub.lib" \
    "$wdf_lib/wdfdriverentry.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a includes flags sources objects
includes=(
    /I "$shim" /I "$wdf_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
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
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$driver/AppleSmcGpioCore.c"
    "$driver/AppleSmcGpio.c"
    "$driver/../AppleSmc/AppleSmcCore.c"
    "$driver/AppleSmcGpioSession.c"
    "$driver/AppleSmcGpioHw.c"
    "$driver/../AppleRtkit/AppleAscCore.c"
    "$driver/../AppleRtkit/AppleRtkitCore.c"
    # The tree's one ACPI _DSD package walker (as AppleMcaAudio links it).
    "$driver/../AppleAgxGpu/cores/agx-dsd-core/agx_dsd.c"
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
    /section:.data,RWP /section:.pdata,RP /entry:FxDriverEntry \
    /debug:full /timestamp:0 "/out:$out/AppleSmcGpio.sys" \
    "/pdb:$out/AppleSmcGpio.pdb" $objects \
    "$wdk_lib/msgpioclxstub.lib" \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

sed 's/\$ARCH\$/arm64/g' "$driver/AppleSmcGpio.inx" > "$out/AppleSmcGpio.inf"
headers=$("$readobj" --file-headers --coff-imports "$out/AppleSmcGpio.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* &&
   $headers == *"Name: WDFLDR.SYS"* ]] || {
    print -u2 "AppleSmcGpio architecture or KMDF import is invalid"
    exit 3
}
# GpioClx is not a PE import: msgpioclxstub.lib contributes a
# .kmdfclassbind$b WDF_CLASS_BIND_INFO naming the L"GPIOClx" class, and
# WDFLDR binds msgpioclx.sys at load time (FxGetNextClassBindInfo walk).
# Verify both markers made it into the image.
python3 - "$out/AppleSmcGpio.sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
if data.find("GPIOClx".encode("utf-16-le")) < 0:
    raise SystemExit("missing GPIOClx class-bind name; msgpioclxstub not linked")
if data.find(b"FxGetNextClassBindInfo") < 0:
    raise SystemExit("missing KMDF class-bind walker; wdfdriverentry stub broken")
PY
shasum -a 256 "$out/AppleSmcGpio.sys" "$out/AppleSmcGpio.pdb" \
    "$out/AppleSmcGpio.inf" > "$out/SHA256SUMS.txt"
print "AppleSmcGpio ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
