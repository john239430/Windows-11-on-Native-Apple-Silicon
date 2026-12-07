#!/bin/bash
# SPDX-License-Identifier: MIT
# Build bcm4388bt.sys (KMDF 1.33, a Bluetooth Extensible Transport for the inbox BthMini) -> $OUT_DIR/bcm4388bt/.
# See ../../env-arm64.sh.
set -e
cd "$(dirname "$0")"
source ../../env-arm64.sh
WDF_INC=$K/microsoft.windows.wdk.arm64/c/Include/wdf/kmdf/1.33
WDF_LIB=$K/microsoft.windows.wdk.arm64/c/Lib/wdf/kmdf/ARM64/1.33
OUT=$OUT_DIR/bcm4388bt
mkdir -p "$OUT"
$CC $KM_CFLAGS -DKMDF_VERSION_MAJOR=1 -DKMDF_VERSION_MINOR=33 -imsvc $WDF_INC /Fo"$OUT/bcm4388bt.obj" -- bcm4388bt.c
$CC $KM_CFLAGS /clang:-fno-builtin /Fo"$OUT/kcrt.obj" -- ../common/kcrt.c
$LD /driver /subsystem:native,10.0 /entry:FxDriverEntry /machine:arm64 /nodefaultlib /release /debug \
    /pdbaltpath:%_PDB% /tsaware:no /osversion:10.0 /version:10.0 /stack:0x40000,0x1000 /out:"$OUT/bcm4388bt.sys" \
    "$OUT/bcm4388bt.obj" "$OUT/kcrt.obj" /libpath:"$WDK_LIB" /libpath:"$WDF_LIB" \
    wdfdriverentry.lib wdfldr.lib ntoskrnl.lib hal.lib ntstrsafe.lib BufferOverflowFastFailK.lib
cp bcm4388bt.inf "$OUT/"
ls -la "$OUT/bcm4388bt.sys"
