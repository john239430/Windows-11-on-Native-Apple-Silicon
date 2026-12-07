#!/bin/bash
# SPDX-License-Identifier: MIT
# Build the UEFI loader (loader.c) with clang + lld-link: OUT/bootmgfw.efi (it takes Windows Boot Manager's place
# on the appended RAM disk and starts the real one from Windows' own disk).
#   MU_ROOT=/path/to/mu [LLVM_BIN=/path/to/llvm/bin] ./build.sh [OUT]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
bin=${LLVM_BIN:-$(dirname "$(command -v clang)")}
inc=${MU_ROOT:?set MU_ROOT to a Mu checkout (for MdePkg headers)}/MU_BASECORE/MdePkg/Include
out=${1:-$here/build}
mkdir -p "$out"
"$bin/clang" --target=aarch64-unknown-windows-msvc -O2 -std=gnu11 -ffreestanding -fshort-wchar -fno-builtin \
    -fno-stack-protector -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables -mgeneral-regs-only \
    -fno-ms-extensions -Wall -Wno-pragma-pack -I"$inc" -I"$inc/AArch64" -c "$here/loader.c" -o "$out/loader.obj"
"$bin/lld-link" /machine:arm64 /subsystem:efi_application /entry:efi_main /nodefaultlib /dynamicbase /base:0x0 \
    /align:4096 /filealign:512 /opt:ref /nologo "/out:$out/bootmgfw.efi" "$out/loader.obj"
ls -la "$out/bootmgfw.efi"
shasum -a 256 "$out/bootmgfw.efi"
