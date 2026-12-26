#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# Cross-compile the Apple Touch ID biometric stack on macOS:
#
#   AppleMesaBio.sys            KMDF WBDI driver (J804/T8152 hardware + stub fallback)
#   AppleMesaBioAdapter.dll     WinBio Sensor/Engine/Storage plug-ins (ARM64 PE DLL)
#
# Variants built:
#   - j804 (default, also copied to $out/AppleMesaBio.sys):
#       Self-contained J804 (T8152 / Apple M6) SEP + Mesa V3 hardware backend
#       with automatic stub fallback on ROOT\AppleMesaBio.
#   - stub:
#       No-hardware bring-up driver (MESA_BIO_ENABLE_J804=0, MESA_BIO_ENABLE_SEP=0).
#   - sep (optional, only if the sibling touchid/ tree is present):
#       Legacy external touchid/ SEP backend (MESA_BIO_ENABLE_SEP=1).
set -euo pipefail

driver=${0:A:h}
project_dir=${driver:h:h}
repo_root=${project_dir:h}
touchid=$repo_root/touchid
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
clang_bin=${CLANG:-${compiler:h}/clang}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
mingw_sysroot=${MINGW_SYSROOT:-$asahi_root/deps/llvm-mingw-20261104/opt/aarch64-w64-mingw32}
out=${OUT_DIR:-$project_dir/build/apple-mesa-bio}
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64

for required in "$compiler" "$linker" "$readobj" \
    "$wdf_lib/wdfdriverentry.lib" "$wdk_lib/ntoskrnl.lib" \
    "$sdk_include/shared/winbio_ioctl.h" "$sdk_include/um/winbio_adapter.h"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed 's/\&##_variable/\&_variable/' "$shim/wdm.h" > "$shim/wdm.h.tmp" && mv "$shim/wdm.h.tmp" "$shim/wdm.h"

typeset -a km_includes km_flags
km_includes=(
    /I "$shim" /I "$wdf_include"
    /I "$wdk_include/km/crt" /I "$wdk_include/km" /I "$wdk_include/shared"
    /I "$sdk_include/shared" /I "$sdk_include/ucrt" /I "$driver"
)
km_flags=(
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

build_driver() {
    variant=$1        # j804 | stub | sep
    j804_enabled=$2
    sep_enabled=$3
    variant_out=$out/$variant
    mkdir -p "$variant_out"

    typeset -a includes sources objects
    includes=($km_includes)
    sources=(
        "$driver/AppleMesaBioCore.c"
        "$driver/AppleMesaBioStub.c"
        "$driver/AppleMesaBio.c"
    )
    if (( j804_enabled )); then
        sources+=(
            "$driver/AppleMesaBioJ804Proto.c"
            "$driver/AppleMesaBioJ804Xart.c"
            "$driver/AppleMesaBioJ804.c"
            "$driver/AppleMesaBioJ804Keystore.c"
        )
    fi
    if (( sep_enabled )); then
        includes+=(/I "$touchid/include" /I "$touchid/sep" /I "$touchid/sbio"
                   /I "$touchid/xart" /I "$touchid/mesa")
        sources+=(
            "$touchid/sep/sep_mailbox.c"
            "$touchid/sep/gt.c"
            "$touchid/sbio/sbio_client.c"
            "$touchid/xart/xart_client.c"
            "$driver/AppleMesaBioPlat.c"
            "$driver/AppleMesaBioSep.c"
        )
    fi

    objects=()
    for source in $sources; do
        object=$variant_out/${source:t:r}.obj
        "$compiler" $km_flags \
            "/DMESA_BIO_ENABLE_J804=$j804_enabled" \
            "/DMESA_BIO_ENABLE_SEP=$sep_enabled" \
            "-DTOUCHID_FREESTANDING=$sep_enabled" \
            $includes "/Fo$object" -- "$source"
        objects+=("$object")
    done

    "$linker" /driver /machine:arm64 /subsystem:native,10.0 /osversion:10.0 \
        /stack:0x40000 /guard:cf /nodefaultlib /tsaware:no \
        /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
        /merge:memset_=.text /section:.text,ERP /section:.rdata,RP \
        /section:.data,RWP /section:.pdata,RP /entry:FxDriverEntry \
        /debug:full /timestamp:0 "/out:$variant_out/AppleMesaBio.sys" \
        "/pdb:$variant_out/AppleMesaBio.pdb" $objects \
        "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
        "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
        "$wdk_lib/bufferoverflowfastfailk.lib" "$wdk_lib/ksecdd.lib"

    headers=$("$readobj" --file-headers --coff-imports "$variant_out/AppleMesaBio.sys")
    [[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
        print -u2 "AppleMesaBio.sys ($variant) is not ARM64"; exit 3
    }
    [[ $headers == *"Name: WDFLDR.SYS"* ]] || {
        print -u2 "AppleMesaBio.sys ($variant) does not import WDFLDR.SYS"; exit 3
    }
    print "  $variant: $variant_out/AppleMesaBio.sys"
}

build_adapter() {
    adapter=$driver/adapters
    adapter_out=$out/adapter
    winbio_inc=$out/winbio-sdk-include
    dll_path=$adapter_out/AppleMesaBioAdapter.dll

    if [[ ! -d $mingw_sysroot || ! -x $clang_bin ]]; then
        print -u2 "missing llvm-mingw sysroot ($mingw_sysroot) or clang ($clang_bin)"
        exit 2
    fi

    mkdir -p "$adapter_out" "$winbio_inc"
    cp "$sdk_include/shared/winbio_types.h" \
       "$sdk_include/shared/winbio_ioctl.h" \
       "$sdk_include/shared/winbio_err.h" \
       "$sdk_include/um/winbio_adapter.h" \
       "$winbio_inc/"

    typeset -a um_flags sources objects
    um_flags=(
        --target=aarch64-w64-mingw32
        "--sysroot=$mingw_sysroot"
        -std=c11 -O2 -Wall -Wextra -Werror
        -Wno-unknown-pragmas -Wno-pragma-pack -Wno-missing-braces
        -Wno-unused-parameter -Wno-microsoft-anon-tag -Wno-ignored-attributes
        -D_ARM64_ -DARM64 -D_WIN64 -DWIN32_LEAN_AND_MEAN
        -DNTDDI_VERSION=0x0A000010 -D_WIN32_WINNT=0x0A00
        -I "$adapter" -I "$driver" -isystem "$winbio_inc"
    )
    sources=(
        "$adapter/AdapterCommon.c"
        "$adapter/SensorAdapter.c"
        "$adapter/EngineAdapter.c"
        "$adapter/StorageAdapter.c"
        "$driver/AppleMesaBioCore.c"
    )
    objects=()
    for source in $sources; do
        object=$adapter_out/${source:t:r}.o
        "$clang_bin" $um_flags -c "$source" -o "$object"
        objects+=("$object")
    done

    mingw_clang_res=(${mingw_sysroot:h}/lib/clang/*(/N))
    if (( ${#mingw_clang_res} == 0 )); then
        print -u2 "missing compiler-rt resource dir under ${mingw_sysroot:h}/lib/clang"
        exit 2
    fi

    "$clang_bin" --target=aarch64-w64-mingw32 "--sysroot=$mingw_sysroot" \
        -resource-dir="${mingw_clang_res[1]}" \
        -rtlib=compiler-rt -unwindlib=none \
        -fuse-ld=lld -shared \
        -Wl,--kill-at -Wl,--no-insert-timestamp -Wl,-Xlink=-integritycheck \
        $objects "$adapter/AppleMesaBioAdapter.def" \
        -lkernel32 -o "$dll_path"

    dll_info=$("$readobj" --file-headers --coff-exports "$dll_path")
    [[ $dll_info == *IMAGE_FILE_MACHINE_ARM64* ]] || {
        print -u2 "AppleMesaBioAdapter.dll is not ARM64"; exit 3
    }
    [[ $dll_info == *IMAGE_DLL_CHARACTERISTICS_FORCE_INTEGRITY* ]] || {
        print -u2 "AppleMesaBioAdapter.dll missing FORCE_INTEGRITY (/INTEGRITYCHECK)"; exit 3
    }
    for exp in WbioQuerySensorInterface WbioQueryEngineInterface WbioQueryStorageInterface; do
        [[ $dll_info == *"Name: $exp"* ]] || {
            print -u2 "AppleMesaBioAdapter.dll missing export: $exp"; exit 3
        }
    done
    cp "$dll_path" "$out/AppleMesaBioAdapter.dll"
    print "  adapter: $dll_path (exports verified)"
}

print "AppleMesaBio ARM64 build"
build_driver j804 1 0
build_driver stub 0 0
typeset -a hash_files
hash_files=(
    "$out/j804/AppleMesaBio.sys"
    "$out/stub/AppleMesaBio.sys"
)
if [[ -d $touchid/sep ]]; then
    build_driver sep 0 1
    hash_files+=("$out/sep/AppleMesaBio.sys")
fi
build_adapter

cp "$out/j804/AppleMesaBio.sys" "$out/AppleMesaBio.sys"
sed 's/\$ARCH\$/arm64/g' "$driver/AppleMesaBio.inx" > "$out/AppleMesaBio.inf"
hash_files+=(
    "$out/AppleMesaBio.sys"
    "$out/AppleMesaBioAdapter.dll"
    "$out/AppleMesaBio.inf"
)

shasum -a 256 $hash_files > "$out/SHA256SUMS.txt"
print "built at $out"
cat "$out/SHA256SUMS.txt"
