#!/bin/sh
# SPDX-License-Identifier: MIT
# Build m6input.sys on macOS or Linux without the WDK:
# clang-cl + lld-link, import libraries from our own .def files.
# Output: out/driver/ (git-ignored). Reproducible: no timestamps (/Brepro),
# host paths remapped.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LLVM=${LLVM:-/opt/homebrew/opt/llvm/bin}
LLD_LINK=${LLD_LINK:-$(command -v lld-link || echo /opt/homebrew/opt/lld/bin/lld-link)}
OUT=${OUT:-$ROOT/out/driver}
mkdir -p "$OUT"
cd "$ROOT"

CFLAGS="--target=aarch64-pc-windows-msvc /nologo /c /O2 /GS- /Gy /kernel /Zl /W4 /WX /Brepro
	/Idriver/include /Idriver/src
	-Wno-unused-parameter -Wno-microsoft-anon-tag -Wno-gnu-zero-variadic-macro-arguments
	/clang:-ffile-prefix-map=$ROOT=/m6input /clang:-ffile-prefix-map=$HOME=/home/builder"

echo "== import libraries (llvm-dlltool, from driver/def)"
"$LLVM/llvm-dlltool" -m arm64 -d driver/def/ntoskrnl.def -l "$OUT/ntoskrnl.lib"
"$LLVM/llvm-dlltool" -m arm64 -d driver/def/hidclass.def -l "$OUT/hidclass.lib"

echo "== compile (clang-cl /kernel, hand-written WDM header)"
for f in m6input m6in_core; do
	# shellcheck disable=SC2086
	"$LLVM/clang-cl" $CFLAGS driver/src/$f.c /Fo"$OUT/$f.obj"
done

echo "== link m6input.sys (lld-link /DRIVER)"
"$LLD_LINK" /nologo /DRIVER /SUBSYSTEM:NATIVE,10.0 /ENTRY:DriverEntry /NODEFAULTLIB \
	/MACHINE:ARM64 /OPT:REF /OPT:ICF /DEBUG:NONE /Brepro /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA \
	/RELEASE /TSAWARE:NO /BASE:0x1C0000000 \
	/MAP:"$OUT/m6input.map" /OUT:"$OUT/m6input.unsigned.sys" \
	"$OUT/m6input.obj" "$OUT/m6in_core.obj" "$OUT/ntoskrnl.lib" "$OUT/hidclass.lib"

CERTS=${CERTS_ROOT:-}
if [ -z "$CERTS" ] && [ -n "${WDK_ROOT:-}" ] && [ -f "$WDK_ROOT/tools/certificates/OEM_Test_Cert_2017.pfx" ]; then
	CERTS="$WDK_ROOT/tools/certificates"
elif [ -z "$CERTS" ] && [ -n "${AURORA_ASAHI_WORKSPACE:-}" ] && [ -f "$AURORA_ASAHI_WORKSPACE/build/deps/wdk-arm64-26100.6584/package/c/tools/certificates/OEM_Test_Cert_2017.pfx" ]; then
	CERTS="$AURORA_ASAHI_WORKSPACE/build/deps/wdk-arm64-26100.6584/package/c/tools/certificates"
elif [ -z "$CERTS" ] && [ -f "/Users/Shared/wm6/deps/microsoft.windows.wdk.arm64.10.0.26100.6584/package/c/tools/certificates/OEM_Test_Cert_2017.pfx" ]; then
	CERTS="/Users/Shared/wm6/deps/microsoft.windows.wdk.arm64.10.0.26100.6584/package/c/tools/certificates"
fi

rm -f "$OUT/m6input.sys"
if [ "${M6_SIGN:-1}" = "1" ] && [ -n "$CERTS" ] && [ -f "$CERTS/OEM_Test_Cert_2017.pfx" ] && command -v osslsigncode >/dev/null 2>&1; then
	echo "== test-sign m6input.sys (osslsigncode)"
	osslsigncode sign \
		-pkcs12 "$CERTS/OEM_Test_Cert_2017.pfx" \
		-pass "" \
		-ac "$CERTS/OEM_Intermediate_Cert_2017.cer" \
		-h sha256 \
		-n "M6 Input HID Minidriver" \
		-time "${M6_SIGN_TIME:-1796716800}" \
		-in "$OUT/m6input.unsigned.sys" \
		-out "$OUT/m6input.sys" >/dev/null
	rm -f "$OUT/m6input.unsigned.sys"
else
	mv "$OUT/m6input.unsigned.sys" "$OUT/m6input.sys"
fi

cp driver/m6input.inf "$OUT/m6input.inf"
ls -l "$OUT/m6input.sys" "$OUT/m6input.inf"
shasum -a 256 "$OUT/m6input.sys" "$OUT/m6input.inf"
