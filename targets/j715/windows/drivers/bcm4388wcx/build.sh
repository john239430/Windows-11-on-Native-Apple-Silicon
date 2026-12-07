#!/bin/bash
# SPDX-License-Identifier: MIT
# Build bcm4388wcx.sys (WiFiCx 1.2, KMDF 1.33, NetAdapterCx 2.4) -> $OUT_DIR/bcm4388wcx/. See ../../env-arm64.sh.
set -e
cd "$(dirname "$0")"
source ../../env-arm64.sh
WDF_INC=$K/microsoft.windows.wdk.arm64/c/Include/wdf/kmdf/1.33
WDF_LIB=$K/microsoft.windows.wdk.arm64/c/Lib/wdf/kmdf/ARM64/1.33
NCX_INC=$WDK_INC/km/netcx/kmdf/adapter/2.4
NET_INC=$SDK_INC/shared/netcx/shared/1.0
NCX_LIB=$WDK_LIB/netcx/kmdf/adapter/2.4
WCX_INC=$WDK_INC/km/wificx/1.2
WCX_LIB=$WDK_LIB/wificx/1.2
TLV_LIB=$WDK_LIB/wlan/2.0
OUT=$OUT_DIR/bcm4388wcx
mkdir -p "$OUT"
FL="$KM_CFLAGS -DKMDF_VERSION_MAJOR=1 -DKMDF_VERSION_MINOR=33 -DNDIS684=1 -DNET_VERSION_MAJOR=2 -DNET_VERSION_MINOR=4 \
    -DWIFI_VERSION_MAJOR=1 -DWIFI_VERSION_MINOR=2 -imsvc $WDF_INC -imsvc $NCX_INC -imsvc $NET_INC -imsvc $WCX_INC -imsvc $WDK_INC/km"
$CC $FL /Fo"$OUT/wl_wificx.obj" -- wl_wificx.c
$CC $FL /Fo"$OUT/wl_chip.obj" -- wl_chip.c
$CC $KM_CFLAGS /TP /Fo"$OUT/kcxx.obj" -- kcxx.cpp
$CC $KM_CFLAGS /clang:-fno-builtin /Fo"$OUT/kcrt.obj" -- ../common/kcrt.c
$LD /driver /subsystem:native,10.0 /entry:FxDriverEntry /machine:arm64 /nodefaultlib /release /debug \
    /pdbaltpath:%_PDB% /tsaware:no /osversion:10.0 /version:10.0 /stack:0x40000,0x1000 /out:"$OUT/bcm4388wcx.sys" \
    "$OUT/wl_wificx.obj" "$OUT/wl_chip.obj" "$OUT/kcxx.obj" "$OUT/kcrt.obj" \
    /libpath:"$WDK_LIB" /libpath:"$WDF_LIB" /libpath:"$NCX_LIB" /libpath:"$WCX_LIB" /libpath:"$TLV_LIB" \
    wdfdriverentry.lib wdfldr.lib netadaptercxstub.lib wificxstub.lib WificxTLVGenParse.lib ntoskrnl.lib hal.lib \
    ntstrsafe.lib ndis.lib BufferOverflowFastFailK.lib
cp bcm4388wcx.inf "$OUT/"
ls -la "$OUT/bcm4388wcx.sys"
