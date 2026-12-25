#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-bcm-wifi-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    test_source=$3
    shift 3

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -I "$root" "$@" "$root/AppleBcmWifiCore.c" \
        "$root/AppleBcmWifiSignedBoot.c" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" core AppleBcmWifiCoreTests.c
build_and_run "$compiler" ring-math AppleBcmWifiRingMathTests.c
build_and_run "$compiler" backplane AppleBcmWifiBackplaneTests.c
build_and_run "$compiler" window AppleBcmWifiWindowTests.c
build_and_run "$compiler" tcm AppleBcmWifiTcmTests.c
build_and_run "$compiler" otp AppleBcmWifiOtpTests.c
build_and_run "$compiler" sha256 AppleBcmWifiSha256Tests.c
build_and_run "$compiler" manifest AppleBcmWifiManifestTests.c
build_and_run "$compiler" protocol AppleBcmWifiProtocolTests.c
build_and_run "$compiler" scan-core AppleBcmWifiScanCoreTests.c \
    "$root/AppleBcmWifiScanCore.c"
build_and_run "$compiler" telemetry AppleBcmWifiTelemetryTests.c
build_and_run "$compiler" signed-boot AppleBcmWifiSignedBootTests.c
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/tests/AppleBcmWifiAdtMacTests.c" -o "$out/adt-mac"
"$out/adt-mac"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang core-sanitize AppleBcmWifiCoreTests.c \
        -fsanitize=address,undefined
    build_and_run clang ring-math-sanitize AppleBcmWifiRingMathTests.c \
        -fsanitize=address,undefined
    build_and_run clang backplane-sanitize AppleBcmWifiBackplaneTests.c \
        -fsanitize=address,undefined
    build_and_run clang window-sanitize AppleBcmWifiWindowTests.c \
        -fsanitize=address,undefined
    build_and_run clang tcm-sanitize AppleBcmWifiTcmTests.c \
        -fsanitize=address,undefined
    build_and_run clang otp-sanitize AppleBcmWifiOtpTests.c \
        -fsanitize=address,undefined
    build_and_run clang sha256-sanitize AppleBcmWifiSha256Tests.c \
        -fsanitize=address,undefined
    build_and_run clang manifest-sanitize AppleBcmWifiManifestTests.c \
        -fsanitize=address,undefined
    build_and_run clang protocol-sanitize AppleBcmWifiProtocolTests.c \
        -fsanitize=address,undefined
    build_and_run clang scan-core-sanitize AppleBcmWifiScanCoreTests.c \
        "$root/AppleBcmWifiScanCore.c" -fsanitize=address,undefined
    build_and_run clang telemetry-sanitize AppleBcmWifiTelemetryTests.c \
        -fsanitize=address,undefined
    build_and_run clang signed-boot-sanitize AppleBcmWifiSignedBootTests.c \
        -fsanitize=address,undefined
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/tests/AppleBcmWifiAdtMacTests.c" -o "$out/adt-mac-sanitize"
    "$out/adt-mac-sanitize"
fi

echo "AppleBcmWifi host tests: all suites passed"
