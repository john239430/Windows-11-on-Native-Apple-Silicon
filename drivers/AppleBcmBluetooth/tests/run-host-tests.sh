#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host-testable coverage for the portable AppleBcmBluetooth*Core modules
# added for physical bring-up (OTP/selector parsing, firmware manifest
# consumer + SHA-256, structured telemetry, DART client contract
# validation, ring topology table, calibration/PTB command builders). The
# pre-existing synthetic-path Core coverage lives in the shared
# tests/AppleBcmWirelessCoreTests.c at the repo root
# (tools/driver test bcm-wireless) and is not duplicated here.

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-bcm-bluetooth-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

compiler=${CC:-cc}

build_and_run() {
    cc=$1
    name=$2
    shift 2
    "$cc" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" -o "$out/$name"
    "$out/$name"
}

build_and_run "$compiler" otp \
    "$root/AppleBcmBluetoothOtp.c" "$root/tests/AppleBcmBluetoothOtpTests.c"

build_and_run "$compiler" manifest \
    "$root/AppleBcmBluetoothManifest.c" \
    "$root/tests/AppleBcmBluetoothManifestTests.c"

build_and_run "$compiler" telemetry \
    "$root/AppleBcmBluetoothTelemetry.c" \
    "$root/tests/AppleBcmBluetoothTelemetryTests.c"

build_and_run "$compiler" core-extended \
    "$root/AppleBcmBluetoothCore.c" "$root/AppleBcmBluetoothOtp.c" \
    "$root/tests/AppleBcmBluetoothCoreExtendedTests.c"

build_and_run "$compiler" physical \
    "$root/AppleBcmBluetoothCore.c" \
    "$root/tests/AppleBcmBluetoothPhysicalTests.c"

# The per-access MMIO planner and the variant table. An out-of-aperture access
# on this platform freezes the whole guest, so this is the only place the
# arithmetic can afford to be wrong.
build_and_run "$compiler" bar-access \
    "$root/AppleBcmBluetoothCore.c" "$root/AppleBcmBluetoothOtp.c" \
    "$root/tests/AppleBcmBluetoothBarAccessTests.c"

# The Windows Bluetooth transport DDI. This is the layer that failed on the
# live J414s with a fully working transport underneath it: bth.inf matched,
# BthMini's AddDevice returned 0xC0000010, and Windows had no radio.
build_and_run "$compiler" bthx \
    "$root/AppleBcmBluetoothCore.c" "$root/AppleBcmBluetoothOtp.c" \
    "$root/tests/AppleBcmBluetoothBthxTests.c"

build_and_run "$compiler" hfp \
    "$root/AppleBcmBtHfpCore.c" \
    "$root/tests/AppleBcmBluetoothHfpTests.c" -lm

if command -v clang >/dev/null 2>&1; then
    build_and_run clang otp-sanitize -fsanitize=address,undefined \
        "$root/AppleBcmBluetoothOtp.c" "$root/tests/AppleBcmBluetoothOtpTests.c"
    build_and_run clang manifest-sanitize -fsanitize=address,undefined \
        "$root/AppleBcmBluetoothManifest.c" \
        "$root/tests/AppleBcmBluetoothManifestTests.c"
    build_and_run clang telemetry-sanitize -fsanitize=address,undefined \
        "$root/AppleBcmBluetoothTelemetry.c" \
        "$root/tests/AppleBcmBluetoothTelemetryTests.c"
    build_and_run clang core-extended-sanitize -fsanitize=address,undefined \
        "$root/AppleBcmBluetoothCore.c" "$root/AppleBcmBluetoothOtp.c" \
        "$root/tests/AppleBcmBluetoothCoreExtendedTests.c"
    build_and_run clang physical-sanitize -fsanitize=address,undefined \
        "$root/AppleBcmBluetoothCore.c" \
        "$root/tests/AppleBcmBluetoothPhysicalTests.c"
    build_and_run clang bar-access-sanitize -fsanitize=address,undefined \
        "$root/AppleBcmBluetoothCore.c" "$root/AppleBcmBluetoothOtp.c" \
        "$root/tests/AppleBcmBluetoothBarAccessTests.c"
    build_and_run clang bthx-sanitize -fsanitize=address,undefined \
        "$root/AppleBcmBluetoothCore.c" "$root/AppleBcmBluetoothOtp.c" \
        "$root/tests/AppleBcmBluetoothBthxTests.c"
    build_and_run clang hfp-sanitize -fsanitize=address,undefined \
        "$root/AppleBcmBtHfpCore.c" \
        "$root/tests/AppleBcmBluetoothHfpTests.c" -lm
fi

echo "AppleBcmBluetooth host tests: PASS"
