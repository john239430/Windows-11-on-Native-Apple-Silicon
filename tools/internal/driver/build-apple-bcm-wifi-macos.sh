#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
asahi_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$asahi_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
compiler=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
readobj=${LLVM_READOBJ:-/opt/homebrew/opt/llvm/bin/llvm-readobj}
out=${OUT_DIR:-$project_dir/build/apple-bcm-wifi}
driver=$project_dir/drivers/AppleBcmWifi
shim=$out/wdk-clang-include
wdk_include=$wdk/Include/10.0.26100.0
sdk_include=$sdk/Include/10.0.26100.0
wdk_lib=$wdk/Lib/10.0.26100.0/km/ARM64
wdf_include=$wdk/Include/wdf/kmdf/1.33
wdf_lib=$wdk/Lib/wdf/kmdf/ARM64/1.33
# Class-extension versions are OVERRIDABLE because they are bound BY NAME at
# image load, by WdfVersionBindClass, before DriverEntry runs. If the running
# OS does not provide the requested version the bind fails and PnP reports
# CM_PROB_FAILED_ADD (0x1F) with STATUS_NOT_SUPPORTED -- with no driver log,
# because none of our code has executed yet. Unlike KmdfLibraryVersion these
# are NOT declared in the INF, so no INF edit can influence them; the only
# lever is what the binary asks for.
# The pinned WDK ships NetAdapterCx 2.0-2.5 and WifiCx 1.0-1.2.
NET_VER=${NET_VER:-2.5}
WIFI_VER=${WIFI_VER:-1.2}
netcx_include=$wdk_include/km/netcx/kmdf/adapter/$NET_VER
netcx_shared=$sdk_include/shared/netcx/shared/1.0
netcx_lib=$wdk_lib/netcx/kmdf/adapter/$NET_VER
wificx_include=$wdk_include/km/wificx/$WIFI_VER
wificx_lib=$wdk_lib/wificx/$WIFI_VER
# Microsoft's own WDI TLV generator/parser, shipped as an ARM64 kernel-mode
# static library. wlan/2.0 is the WiFiCx model (its WiFiCxModel.xml tracks
# dot11wificxintf.h); wlan/1.0 is the legacy NDIS WDI model and must NOT be
# used here. See drivers/AppleBcmWifi/AppleBcmWifiWdi.h.
wlan_tlv_lib=$wdk_lib/wlan/2.0/WificxTLVGenParse.lib

for required in "$compiler" "$linker" "$readobj" \
    "$wificx_include/wificx.h" "$netcx_include/netadaptercx.h" \
    "$wificx_lib/wificxstub.lib" "$netcx_lib/netadaptercxstub.lib" \
    "$wlan_tlv_lib" \
    "$wdf_lib/wdfdriverentry.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_include/km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"
typeset -a includes flags sources objects
includes=(
    /I "$shim" /I "$wdf_include" /I "$netcx_include" /I "$netcx_shared"
    /I "$wificx_include"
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
    /clang:-Wno-extra-tokens
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE /DDBG=1
    /DKMDF_VERSION_MAJOR=1 /DKMDF_VERSION_MINOR=33
    /DNET_VERSION_MAJOR=${NET_VER%%.*} /DNET_VERSION_MINOR=${NET_VER##*.}
    /DWIFI_VERSION_MAJOR=${WIFI_VER%%.*} /DWIFI_VERSION_MINOR=${WIFI_VER##*.}
    /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
)
sources=(
    "$driver/AppleBcmWifi.c"
    "$driver/AppleBcmWifiCore.c"
    "$driver/AppleBcmWifiSignedBoot.c"
    "$driver/AppleBcmWifiHardware.c"
    "$driver/AppleBcmWifiScanCore.c"
    "$driver/AppleBcmWifiWdi.c"
    "$driver/AppleBcmWifiWdiAlloc.cpp"
    "$driver/../AppleWifiCommon/WifiCountry.c"
    "$driver/../AppleBcmCommon/AppleDartClientAbi.c"
    "$driver/../AppleBcmCommon/AppleBcmMsiDiag.c"
    "$driver/../AppleBcmCommon/AppleBcmInterruptDiag.c"
    "$driver/../AppleBcmCommon/AppleBcmDartClient.c"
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
    /debug:full /timestamp:0 "/out:$out/AppleBcmWifi.sys" \
    "/pdb:$out/AppleBcmWifi.pdb" $objects \
    "$wificx_lib/wificxstub.lib" "$netcx_lib/netadaptercxstub.lib" \
    "$wlan_tlv_lib" \
    "$wdf_lib/wdfdriverentry.lib" "$wdf_lib/wdfldr.lib" \
    "$wdk_lib/ntoskrnl.lib" "$wdk_lib/hal.lib" "$wdk_lib/libcntpr.lib" \
    "$wdk_lib/ksecdd.lib" \
    "$wdk_lib/bufferoverflowfastfailk.lib"

sed 's/\$ARCH\$/arm64/g' "$driver/AppleBcmWifi.inx" > "$out/AppleBcmWifi.inf"
headers=$("$readobj" --file-headers --coff-imports "$out/AppleBcmWifi.sys")
[[ $headers == *IMAGE_FILE_MACHINE_ARM64* && \
   $headers == *"Name: WDFLDR.SYS"* ]] || {
    print -u2 'AppleBcmWifi architecture or KMDF import is invalid'; exit 3
}
shasum -a 256 "$out/AppleBcmWifi.sys" "$out/AppleBcmWifi.pdb" \
    "$out/AppleBcmWifi.inf" > "$out/SHA256SUMS.txt"
print "AppleBcmWifi ARM64 package built at $out"
cat "$out/SHA256SUMS.txt"
