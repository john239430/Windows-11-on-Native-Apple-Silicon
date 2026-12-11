#!/bin/bash
# SPDX-License-Identifier: MIT
# Build g16cc.exe (Windows ARM64, CRT-free) with llvm-mingw.
#   LLVM_MINGW=<llvm-mingw>/bin ./build.sh [out-dir]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
bin=${LLVM_MINGW:?set LLVM_MINGW to llvm-mingw/bin}
out=${1:-$here/build}
mkdir -p "$out"
"$bin/llvm-dlltool" -m arm64 -d "$here/kernel32.def" -l "$out/libkernel32.a"
inc=(-I"$repo/gpu/g17-triangle-client/src" -I"$repo/drivers/AppleAgxWddm/core"
     -I"$repo/drivers/AppleAgxGpu/cores/kmd-uapi-core" -I"$repo/drivers/AppleAgxGpu/cores/agx-uat-core")
cflags=(-std=c11 -O2 -Wall -Wextra -Werror -ffreestanding -ffunction-sections -fdata-sections
        -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 "${inc[@]}")
"$bin/aarch64-w64-mingw32-clang" "${cflags[@]}" -c "$here/g16cc.c" -o "$out/g16cc.o"
"$bin/aarch64-w64-mingw32-clang" "${cflags[@]}" -fno-builtin -c "$repo/gpu/g17-triangle-client/src/g17tc_rt.c" -o "$out/rt.o"
"$bin/aarch64-w64-mingw32-clang" -nostdlib -Wl,-e,g16cc_entry -Wl,--subsystem,console -Wl,--gc-sections \
    -Wl,--no-insert-timestamp "$out/g16cc.o" "$out/rt.o" -L"$out" -lkernel32 -o "$out/g16cc.exe"
"$bin/llvm-strip" "$out/g16cc.exe"
"$bin/llvm-objdump" -p "$out/g16cc.exe" | grep -E "DLL Name|Machine|Subsystem" || true
ls -la "$out/g16cc.exe"
