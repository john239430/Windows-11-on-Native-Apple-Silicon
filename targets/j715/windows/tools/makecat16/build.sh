#!/bin/bash
# SPDX-License-Identifier: MIT
# Build makecat16.exe (ARM64 console program; Windows' own catalog functions in wintrust.dll) with
# llvm-mingw (https://github.com/mstorsjo/llvm-mingw, ucrt variant):
#   LLVM_MINGW  the llvm-mingw folder (with bin/aarch64-w64-mingw32-clang)
#   OUT_DIR     default out/ two folders up
set -e
cd "$(dirname "$0")"
: "${LLVM_MINGW:?set LLVM_MINGW to the llvm-mingw folder}"
OUT_DIR=${OUT_DIR:-$(cd ../.. && pwd)/out}
mkdir -p "$OUT_DIR"
"$LLVM_MINGW/bin/aarch64-w64-mingw32-clang" -O2 -municode -Wall -o "$OUT_DIR/makecat16.exe" makecat16.c -lwintrust
ls -la "$OUT_DIR/makecat16.exe"
