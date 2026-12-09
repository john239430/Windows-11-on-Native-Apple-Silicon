#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build AuroraControl.exe (native ARM64 Win32 GUI) from macOS via llvm-mingw.
set -euo pipefail

app_dir=${0:A:h}
project_dir=${app_dir:h:h}
toolchains=${TOOLCHAINS:?set TOOLCHAINS}
cc=${CC:-$toolchains/llvm-mingw/bin/aarch64-w64-mingw32-clang}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/aurora-control}

[[ -x $cc ]] || { print -u2 "missing compiler: $cc"; exit 2; }
mkdir -p "$out"

"$cc" -O2 -Wall -Wextra -Werror -municode -mwindows \
    -I"$project_dir/include" \
    "$app_dir/AuroraControl.c" \
    -lcomctl32 -lsetupapi -lhid -ldwmapi -lshell32 -lgdi32 -luser32 \
    -o "$out/AuroraControl.exe"

headers=$("$readobj" --file-headers "$out/AuroraControl.exe")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* ]] || {
    print -u2 "AuroraControl.exe is not ARM64"
    exit 3
}

shasum -a 256 "$out/AuroraControl.exe" > "$out/SHA256SUMS.txt"
print "AuroraControl ARM64 built at $out"
cat "$out/SHA256SUMS.txt"
