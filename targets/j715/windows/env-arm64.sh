# SPDX-License-Identifier: MIT
# Cross-build environment for the J715 Windows drivers on macOS or Linux: LLVM clang-cl/lld-link and the
# Microsoft WDK/SDK NuGet packages extracted locally (10.0.28000; 10.0.26100 also works).
#
#   WINKITS   folder holding the extracted packages microsoft.windows.wdk.arm64, microsoft.windows.sdk.cpp
#             and microsoft.windows.sdk.cpp.arm64 (each with its c/ folder)
#   LLVM_BIN  folder holding clang-cl and lld-link (for example Homebrew's llvm/bin)
#   WINKITS_VERSION  the Include/Lib version folder, default 10.0.28000.0
#   OUT_DIR   where builds go, default out/ next to this file
: "${WINKITS:?set WINKITS to the folder with the extracted WDK/SDK NuGet packages}"
: "${LLVM_BIN:?set LLVM_BIN to the folder with clang-cl and lld-link}"
J715_WINDOWS=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT_DIR=${OUT_DIR:-$J715_WINDOWS/out}
K=$WINKITS
V=${WINKITS_VERSION:-10.0.28000.0}
LLVM=$LLVM_BIN
WDK_INC=$K/microsoft.windows.wdk.arm64/c/Include/$V
SDK_INC=$K/microsoft.windows.sdk.cpp/c/Include/$V
WDK_LIB=$K/microsoft.windows.wdk.arm64/c/Lib/$V/km/ARM64
CC="$LLVM/clang-cl"
LD="$LLVM/lld-link"
KM_CFLAGS="--target=aarch64-pc-windows-msvc /c /kernel /GS- /Zl /O2 /W3 /Z7 /Gy \
 -D_ARM64_ -DARM64 -D_WIN64 -D_KERNEL_MODE -DNTDDI_VERSION=0x0A000010 -D_WIN32_WINNT=0x0A00 \
 -DWINVER=0x0A00 -DWINNT=1 -DPOOL_NX_OPTIN=1 \
 -imsvc $WDK_INC/km/crt -imsvc $WDK_INC/km -imsvc $WDK_INC/shared -imsvc $SDK_INC/shared"
mkdir -p "$OUT_DIR"
